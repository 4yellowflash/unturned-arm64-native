#include "steamcore/cm_client.hpp"
#include "steamcore/crypto.hpp"
#include "steamcore/depot_downloader.hpp"
#include "steamcore/http.hpp"
#include "steamcore/protobuf.hpp"

#include <steam/isteamnetworkingmessages.h>
#include <steam/isteamnetworkingutils.h>
#include <steam/steamnetworkingsockets.h>
#include <steam/steamnetworkingcustomsignaling.h>
#include <steam/steamnetworkingtypes.h>

#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define STEAM_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

// Linux Steamworks SDK uses pack(4) for callback structs
#pragma pack(push, 4)

struct CallbackMsg_t {
    int32_t m_hSteamUser;
    int32_t m_iCallback;
    uint8_t* m_pubParam;
    int32_t m_cubParam;
};

struct SteamAPICallCompleted_t {
    static constexpr int k_iCallback = 703;
    uint64_t m_hAsyncCall;
    int32_t m_iCallback_result;
    uint32_t m_cubParam;
};

struct SteamServersConnected_t {
    static constexpr int k_iCallback = 101;
};

struct SteamServerConnectFailure_t {
    static constexpr int k_iCallback = 102;
    int32_t m_eResult;
    uint8_t m_bStillRetrying;
};

struct SteamServersDisconnected_t {
    static constexpr int k_iCallback = 103;
    int32_t m_eResult;
};

struct GSPolicyResponse_t {
    static constexpr int k_iCallback = 115;
    uint8_t m_bSecure;
};

struct ValidateAuthTicketResponse_t {
    static constexpr int k_iCallback = 143;
    uint64_t m_SteamID;
    int32_t m_eAuthSessionResponse;
    uint64_t m_OwnerSteamID;
};

struct SteamUGCQueryCompleted_t {
    static constexpr int k_iCallback = 3401;
    uint64_t m_handle;
    int32_t m_eResult;
    uint32_t m_unNumResultsReturned;
    uint32_t m_unTotalMatchingResults;
    uint8_t m_bCachedData;
    char m_rgchNextCursor[256];
};

struct DownloadItemResult_t {
    static constexpr int k_iCallback = 3406;
    uint32_t m_unAppID;
    uint64_t m_nPublishedFileId;
    int32_t m_eResult;
};

struct SteamInventoryResultReady_t {
    static constexpr int k_iCallback = 4700;
    int32_t m_handle;
    int32_t m_result;
};

struct SteamItemDetails_t {
    uint64_t m_itemId;
    int32_t m_iDefinition;
    uint16_t m_unQuantity;
    uint16_t m_unFlags;
};
static_assert(sizeof(SteamItemDetails_t) == 16, "SteamItemDetails_t must be 16 bytes");

struct SteamUGCDetails_t {
    uint64_t m_nPublishedFileId;
    int32_t m_eResult;
    int32_t m_eFileType;
    uint32_t m_nCreatorAppID;
    uint32_t m_nConsumerAppID;
    char m_rgchTitle[129];
    char m_rgchDescription[8000];
    uint64_t m_ulSteamIDOwner;
    uint32_t m_rtimeCreated;
    uint32_t m_rtimeUpdated;
    uint32_t m_rtimeAddedToUserList;
    int32_t m_eVisibility;
    uint8_t m_bBanned;
    uint8_t m_bAcceptedForUse;
    uint8_t m_bTagsTruncated;
    char m_rgchTags[1025];
    uint64_t m_hFile;
    uint64_t m_hPreviewFile;
    char m_pchFileName[260];
    int32_t m_nFileSize;
    int32_t m_nPreviewFileSize;
    char m_rgchURL[256];
    uint32_t m_unVotesUp;
    uint32_t m_unVotesDown;
    float m_flScore;
    uint32_t m_unNumChildren;
};

struct FakeIPResult_t {
    int32_t m_eResult;
    SteamNetworkingIdentity m_identity;
    uint32_t m_unIP;
    uint16_t m_unPorts[8];
};

#pragma pack(pop)

// Unique non-null sentinel pointers for flat C interface handles
static int g_sentinel_client = 1;
static int g_sentinel_gameserver = 2;
static int g_sentinel_ugc = 3;
static int g_sentinel_utils = 4;
static int g_sentinel_inventory = 5;
static int g_sentinel_networking = 6;
static int g_sentinel_gs_stats = 7;
static int g_sentinel_http = 8;

struct QueuedCallback {
    int32_t user = 1;
    int32_t callback_id = 0;
    std::vector<uint8_t> data;
};

struct ApiCallResult {
    int32_t callback_id = 0;
    bool failed = false;
    std::vector<uint8_t> data;
};

struct UgcQueryState {
    std::vector<uint64_t> requested_ids;
    std::vector<steamcore::PublishedFileInfo> results;
    bool return_children = false;
    bool return_kv_tags = false;
};

struct ActiveAuthTicket {
    uint64_t steamid = 0;
    uint32_t crc = 0;
    std::vector<uint8_t> ticket;
};

struct InventoryItemProps {
    std::map<std::string, std::string> values; // lowercase key -> value
    std::vector<std::string> key_order;        // original key names for empty-property listing
};

struct InventoryResultData {
    int32_t eresult = 2; // k_EResultFail
    uint64_t steamid = 0;
    uint32_t appid = 0;
    uint32_t timestamp = 0;
    std::vector<SteamItemDetails_t> items;
    std::vector<InventoryItemProps> item_props;
};

struct GameServerState {
    std::mutex mu;
    bool initialized = false;
    bool gns_initialized = false;
    bool manual_dispatch = false;
    uint32_t appid = 304930;
    uint32_t bind_ip = 0;
    uint16_t game_port = 27015;
    uint16_t query_port = 27016;
    int32_t server_mode = 0;
    std::string version_string;

    // Metadata for A2S responder
    std::string product = "unturned";
    std::string mod_dir = "unturned";
    std::string game_desc = "Unturned";
    std::string server_name = "Unturned Server";
    std::string map_name = "PEI";
    std::atomic<bool> map_name_set{false};
    std::string game_tags;
    std::string game_data;
    std::string region;
    int32_t max_players = 24;
    int32_t bot_players = 0;
    bool dedicated = true;
    bool password_protected = false;
    bool advertise = false;
    std::map<std::string, std::string> kv_rules;
    std::map<uint64_t, std::pair<std::string, uint32_t>> players;

    // Workshop UGC (isolated from GameServer CM)
    uint32_t workshop_depot_id = 0;
    std::filesystem::path workshop_dir;
    uint64_t next_ugc_handle = 1;
    std::map<uint64_t, UgcQueryState> ugc_queries;
    std::map<uint64_t, steamcore::PublishedFileInfo> ugc_details_cache;
    std::set<uint64_t> ugc_downloading;
    std::mutex ugc_cm_mu;
    std::unique_ptr<steamcore::SteamCMClient> ugc_cm;

    // Auth tickets
    std::map<uint64_t, ActiveAuthTicket> active_tickets;

    // Inventory deserialized results (verified against Valve SerializeResult HMAC-SHA1 format)
    std::atomic<int32_t> next_inv_handle{1};
    std::map<int32_t, InventoryResultData> inv_results;

    // Steam CM client (GameServer session ONLY)
    std::unique_ptr<steamcore::SteamCMClient> cm;
    std::atomic<bool> logged_on{false};
    std::atomic<bool> vac_secure{false};
    std::mutex gns_ready_mu;
    std::set<uint32_t> gns_ready_conns;
    uint32_t current_cb_connected_conn = 0;
    std::atomic<bool> want_logged_on{false};
    std::atomic<bool> shutting_down{false};
    std::atomic<bool> reconnecting{false};
    std::string logon_token;
    bool logon_anonymous = false;

    // Callbacks & async API calls
    std::mutex cb_mu;
    std::deque<QueuedCallback> cb_queue;
    QueuedCallback current_cb;
    bool has_current_cb = false;

    std::atomic<uint64_t> next_api_call{1};
    std::map<uint64_t, ApiCallResult> api_calls;

    // A2S UDP responder
    std::atomic<bool> a2s_stop{false};
    int a2s_fd = -1;
    std::thread a2s_thread;

    // Background worker threads
    std::mutex worker_mu;
    std::vector<std::thread> workers;

    void push_callback(int32_t cb_id, const void* payload, size_t len) {
        QueuedCallback q;
        q.user = 1;
        q.callback_id = cb_id;
        if (payload && len > 0) {
            const auto* p = static_cast<const uint8_t*>(payload);
            q.data.assign(p, p + len);
        }
        std::lock_guard<std::mutex> lk(cb_mu);
        cb_queue.push_back(std::move(q));
    }

    void complete_api_call(uint64_t handle, int32_t cb_id, const void* payload, size_t len, bool failed = false) {
        ApiCallResult r;
        r.callback_id = cb_id;
        r.failed = failed;
        if (payload && len > 0) {
            const auto* p = static_cast<const uint8_t*>(payload);
            r.data.assign(p, p + len);
        }
        {
            std::lock_guard<std::mutex> lk(cb_mu);
            api_calls[handle] = std::move(r);
        }
        SteamAPICallCompleted_t comp{};
        comp.m_hAsyncCall = handle;
        comp.m_iCallback_result = cb_id;
        comp.m_cubParam = static_cast<uint32_t>(len);
        push_callback(SteamAPICallCompleted_t::k_iCallback, &comp, sizeof(comp));
    }

    void spawn_worker(std::function<void()> fn) {
        std::lock_guard<std::mutex> lk(worker_mu);
        workers.emplace_back(std::move(fn));
    }

    void join_workers() {
        std::vector<std::thread> tmp;
        {
            std::lock_guard<std::mutex> lk(worker_mu);
            tmp.swap(workers);
        }
        for (auto& t : tmp) {
            if (t.joinable()) t.join();
        }
    }
};

static GameServerState g_gs;

uint32_t detect_appid() {
    if (const char* env = std::getenv("SteamAppId")) {
        if (*env) return static_cast<uint32_t>(std::strtoul(env, nullptr, 10));
    }
    if (const char* env = std::getenv("SteamGameId")) {
        if (*env) return static_cast<uint32_t>(std::strtoul(env, nullptr, 10));
    }
    std::ifstream ifs("steam_appid.txt");
    uint32_t id = 0;
    if (ifs >> id && id != 0) return id;
    return 304930; // Unturned default
}

void on_gns_debug_output(ESteamNetworkingSocketsDebugOutputType eType, const char* pszMsg) {
    if (!pszMsg) return;
    if (!steamcore::steam_debug_enabled() && eType > k_ESteamNetworkingSocketsDebugOutputType_Error) return;
    std::fprintf(stderr, "[libsteam_api-arm64][GNS:%d] %s\n", static_cast<int>(eType), pszMsg);
}

class SteamCMP2PSignaling final : public ISteamNetworkingConnectionSignaling {
public:
    bool SendSignal(HSteamNetConnection /*hConn*/, const SteamNetConnectionInfo_t& info,
                    const void* pMsg, int cbMsg) override {
        if (!pMsg || cbMsg <= 0 || !g_gs.cm || !g_gs.logged_on.load()) return false;
        uint64_t dest = info.m_identityRemote.GetSteamID64();
        if (dest == 0) return false;
        return g_gs.cm->send_p2p_connection_info(dest, g_gs.appid, pMsg, static_cast<size_t>(cbMsg));
    }
    void Release() override {}
};

static SteamCMP2PSignaling g_p2p_signaling;

class SteamCMP2PRecvContext final : public ISteamNetworkingSignalingRecvContext {
public:
    ISteamNetworkingConnectionSignaling* OnConnectRequest(
        HSteamNetConnection /*hConn*/,
        const SteamNetworkingIdentity& identityPeer,
        int nLocalVirtualPort) override {
        if (steamcore::steam_debug_enabled()) {
            std::fprintf(stderr, "[libsteam_api-arm64][P2P] Incoming Server Code connect request from steamid=%llu vport=%d\n",
                         static_cast<unsigned long long>(identityPeer.GetSteamID64()), nLocalVirtualPort);
        }
        return &g_p2p_signaling;
    }
    void SendRejectionSignal(const SteamNetworkingIdentity& identityPeer,
                             const void* pMsg, int cbMsg) override {
        if (!pMsg || cbMsg <= 0 || !g_gs.cm || !g_gs.logged_on.load()) return;
        uint64_t dest = identityPeer.GetSteamID64();
        if (dest != 0) {
            g_gs.cm->send_p2p_connection_info(dest, g_gs.appid, pMsg, static_cast<size_t>(cbMsg));
        }
    }
};

static SteamCMP2PRecvContext g_p2p_recv_ctx;

ISteamNetworkingConnectionSignaling* on_gns_create_connection_signaling(
    ISteamNetworkingSockets* /*pLocalInterface*/,
    const SteamNetworkingIdentity& /*identityPeer*/,
    int /*nLocalVirtualPort*/,
    int /*nRemoteVirtualPort*/) {
    return &g_p2p_signaling;
}

void install_valve_networking_cert(uint32_t appid) {
    auto* sns = SteamNetworkingSockets();
    if (!sns || !g_gs.cm || !g_gs.cm->is_logged_in()) return;

    int cbReq = 0;
    SteamDatagramErrMsg errMsg{};
    if (!sns->GetCertificateRequest(&cbReq, nullptr, errMsg) || cbReq <= 0) {
        std::fprintf(stderr, "[libsteam_api-arm64] GetCertificateRequest(size) failed: %s\n", errMsg);
        return;
    }
    std::vector<uint8_t> reqBuf(static_cast<size_t>(cbReq));
    if (!sns->GetCertificateRequest(&cbReq, reqBuf.data(), errMsg)) {
        std::fprintf(stderr, "[libsteam_api-arm64] GetCertificateRequest(data) failed: %s\n", errMsg);
        return;
    }

    // Parse CMsgSteamDatagramCertificateRequest.cert (field 1) -> CMsgSteamDatagramCertificate.key_data (field 2, 32-byte Ed25519 pubkey)
    std::vector<uint8_t> key_data;
    steamcore::PbReader r1(reqBuf);
    steamcore::PbField f1;
    while (r1.next(f1)) {
        if (f1.field_number == 1 && f1.wire_type == 2) {
            steamcore::PbReader r2(f1.data, f1.len);
            steamcore::PbField f2;
            while (r2.next(f2)) {
                if (f2.field_number == 2 && f2.wire_type == 2) {
                    key_data = f2.as_bytes();
                }
            }
        }
    }
    if (key_data.size() != 32) {
        std::fprintf(stderr, "[libsteam_api-arm64] Unexpected Ed25519 key_data size=%zu\n", key_data.size());
        return;
    }

    std::vector<uint8_t> signed_cert;
    std::string cm_err;
    if (!g_gs.cm->request_networking_cert(appid, key_data, signed_cert, &cm_err)) {
        std::fprintf(stderr, "[libsteam_api-arm64] Steam CM cert request failed: %s\n", cm_err.c_str());
        return;
    }

    if (!sns->SetCertificate(signed_cert.data(), static_cast<int>(signed_cert.size()), errMsg)) {
        std::fprintf(stderr, "[libsteam_api-arm64] SetCertificate failed: %s\n", errMsg);
        return;
    }
    if (steamcore::steam_debug_enabled()) std::fprintf(
        stderr,
        "[libsteam_api-arm64] Valve-signed SteamDatagram certificate installed OK (%zu bytes)!\n",
        signed_cert.size());
}

bool ensure_ugc_cm_locked(std::string* err) {
    if (g_gs.ugc_cm && g_gs.ugc_cm->is_connected() && g_gs.ugc_cm->is_logged_in()) {
        return true;
    }
    g_gs.ugc_cm = std::make_unique<steamcore::SteamCMClient>();
    if (!g_gs.ugc_cm->connect(err) || !g_gs.ugc_cm->login_anonymous(err)) {
        g_gs.ugc_cm.reset();
        return false;
    }
    std::fprintf(
        stderr,
        "[libsteam_api-arm64][UGC] Isolated anonymous Workshop CM ready (SteamID=%llu, CellID=%u)\n",
        static_cast<unsigned long long>(g_gs.ugc_cm->steamid()),
        g_gs.ugc_cm->cell_id());
    return true;
}

void schedule_gs_reconnect() {
    if (g_gs.shutting_down.load() || !g_gs.want_logged_on.load()) return;
    if (g_gs.reconnecting.exchange(true)) return;
    g_gs.logged_on.store(false);

    g_gs.spawn_worker([]() {
        int attempt = 0;
        while (!g_gs.shutting_down.load() && g_gs.want_logged_on.load()) {
            ++attempt;
            std::this_thread::sleep_for(std::chrono::seconds(attempt == 1 ? 2 : 5));
            if (g_gs.shutting_down.load() || !g_gs.want_logged_on.load()) break;

            uint32_t appid = 0;
            std::string tok;
            bool anon = false;
            {
                std::lock_guard<std::mutex> lk(g_gs.mu);
                appid = g_gs.appid;
                tok = g_gs.logon_token;
                anon = g_gs.logon_anonymous;
            }

            std::string err;
            bool ok = g_gs.cm && g_gs.cm->connect(&err) &&
                      (anon ? g_gs.cm->login_anonymous_gameserver(appid, &err)
                            : g_gs.cm->login_gameserver_token(appid, tok, &err));
            if (ok) {
                g_gs.logged_on.store(true);
                if (steamcore::steam_debug_enabled()) std::fprintf(
                    stderr,
                    "[libsteam_api-arm64][CM] Reconnected Steam CM GameServer OK (attempt=%d, SteamID=%llu)\n",
                    attempt,
                    static_cast<unsigned long long>(g_gs.cm->steamid()));
                install_valve_networking_cert(appid);
                {
                    std::lock_guard<std::mutex> lk(g_gs.mu);
                    uint32_t gs_flags = 13u | (g_gs.server_mode == 3 ? 2u : 0u);
                    g_gs.cm->send_gs_server_type(
                        appid, gs_flags, g_gs.game_port, g_gs.query_port,
                        g_gs.mod_dir.empty() ? "unturned" : g_gs.mod_dir,
                        g_gs.version_string.empty() ? "1.0.0.0" : g_gs.version_string);
                }
                break;
            }
            std::fprintf(
                stderr,
                "[libsteam_api-arm64][CM] Reconnect attempt %d failed: %s\n",
                attempt,
                err.c_str());
        }
        g_gs.reconnecting.store(false);
    });
}

void on_gns_connection_status_changed(SteamNetConnectionStatusChangedCallback_t* pInfo) {
    if (!pInfo) return;
    if (steamcore::steam_debug_enabled()) std::fprintf(
        stderr,
        "[libsteam_api-arm64][GNS] ConnStatus h=%u old=%d new=%d end=%d msg='%s'\n",
        pInfo->m_hConn,
        static_cast<int>(pInfo->m_eOldState),
        static_cast<int>(pInfo->m_info.m_eState),
        pInfo->m_info.m_eEndReason,
        pInfo->m_info.m_szEndDebug);
    g_gs.push_callback(
        SteamNetConnectionStatusChangedCallback_t::k_iCallback,
        pInfo,
        sizeof(SteamNetConnectionStatusChangedCallback_t));
}

void a2s_append_str(std::vector<uint8_t>& buf, const std::string& s) {
    buf.insert(buf.end(), s.begin(), s.end());
    buf.push_back(0);
}

void a2s_responder_loop(int fd) {
    uint8_t rx[1400];
    while (!g_gs.a2s_stop.load()) {
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        ssize_t n = ::recvfrom(fd, rx, sizeof(rx), 0, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (n < 5) continue;
        if (rx[0] != 0xFF || rx[1] != 0xFF || rx[2] != 0xFF || rx[3] != 0xFF) continue;

        uint8_t type = rx[4];
        std::vector<uint8_t> tx;
        tx.insert(tx.end(), {0xFF, 0xFF, 0xFF, 0xFF});

        if (type == 0x54) { // A2S_INFO
            std::lock_guard<std::mutex> lk(g_gs.mu);
            char ipbuf[INET_ADDRSTRLEN]{};
            ::inet_ntop(AF_INET, &peer.sin_addr, ipbuf, sizeof(ipbuf));
            if (steamcore::steam_debug_enabled()) std::fprintf(stderr, "[libsteam_api-arm64][A2S] A2S_INFO from %s:%u -> replying map='%s' game_port=%u\n",
                         ipbuf, ntohs(peer.sin_port), g_gs.map_name.c_str(), g_gs.game_port);
            tx.push_back(0x49); // 'I'
            tx.push_back(17);   // protocol
            a2s_append_str(tx, g_gs.server_name);
            a2s_append_str(tx, g_gs.map_name);
            a2s_append_str(tx, g_gs.mod_dir);
            a2s_append_str(tx, g_gs.game_desc);
            uint16_t app16 = static_cast<uint16_t>(g_gs.appid & 0xFFFF);
            tx.push_back(static_cast<uint8_t>(app16 & 0xFF));
            tx.push_back(static_cast<uint8_t>((app16 >> 8) & 0xFF));
            tx.push_back(static_cast<uint8_t>(std::min<size_t>(255, g_gs.players.size())));
            tx.push_back(static_cast<uint8_t>(std::clamp(g_gs.max_players, 0, 255)));
            tx.push_back(static_cast<uint8_t>(std::clamp(g_gs.bot_players, 0, 255)));
            tx.push_back('d'); // dedicated
            tx.push_back('l'); // linux
            tx.push_back(g_gs.password_protected ? 1 : 0);
            tx.push_back(g_gs.vac_secure.load() ? 1 : 0); // VAC status confirmed by Valve Steam CM
            a2s_append_str(tx, g_gs.version_string.empty() ? "1.0.0.0" : g_gs.version_string);
            // EDF: port (0x80) | steamid (0x10) | keywords (0x20) | gameid (0x01)
            uint8_t edf = 0x80 | 0x10 | 0x01;
            if (!g_gs.game_tags.empty()) edf |= 0x20;
            tx.push_back(edf);
            tx.push_back(static_cast<uint8_t>(g_gs.game_port & 0xFF));
            tx.push_back(static_cast<uint8_t>((g_gs.game_port >> 8) & 0xFF));
            uint64_t sid = g_gs.cm ? g_gs.cm->steamid() : 0;
            for (int i = 0; i < 8; ++i) tx.push_back(static_cast<uint8_t>((sid >> (i * 8)) & 0xFF));
            if (!g_gs.game_tags.empty()) a2s_append_str(tx, g_gs.game_tags);
            uint64_t gid = g_gs.appid;
            for (int i = 0; i < 8; ++i) tx.push_back(static_cast<uint8_t>((gid >> (i * 8)) & 0xFF));
            ::sendto(fd, tx.data(), tx.size(), 0, reinterpret_cast<sockaddr*>(&peer), peer_len);
        } else if (type == 0x55) { // A2S_PLAYER
            if (n >= 9 && (rx[5] == 0xFF && rx[6] == 0xFF && rx[7] == 0xFF && rx[8] == 0xFF)) {
                tx.insert(tx.end(), {0x41, 0x11, 0x22, 0x33, 0x44}); // S2C_CHALLENGE
            } else {
                std::lock_guard<std::mutex> lk(g_gs.mu);
                tx.push_back(0x44); // 'D'
                tx.push_back(static_cast<uint8_t>(std::min<size_t>(255, g_gs.players.size())));
                uint8_t idx = 0;
                for (const auto& [_, p] : g_gs.players) {
                    tx.push_back(idx++);
                    a2s_append_str(tx, p.first);
                    uint32_t score = p.second;
                    for (int i = 0; i < 4; ++i) tx.push_back(static_cast<uint8_t>((score >> (i * 8)) & 0xFF));
                    for (int i = 0; i < 4; ++i) tx.push_back(0); // duration float
                }
            }
            ::sendto(fd, tx.data(), tx.size(), 0, reinterpret_cast<sockaddr*>(&peer), peer_len);
        } else if (type == 0x56) { // A2S_RULES
            if (n >= 9 && (rx[5] == 0xFF && rx[6] == 0xFF && rx[7] == 0xFF && rx[8] == 0xFF)) {
                tx.insert(tx.end(), {0x41, 0x11, 0x22, 0x33, 0x44});
            } else {
                std::lock_guard<std::mutex> lk(g_gs.mu);
                tx.push_back(0x45); // 'E'
                uint16_t cnt = static_cast<uint16_t>(g_gs.kv_rules.size());
                tx.push_back(static_cast<uint8_t>(cnt & 0xFF));
                tx.push_back(static_cast<uint8_t>((cnt >> 8) & 0xFF));
                for (const auto& [k, v] : g_gs.kv_rules) {
                    a2s_append_str(tx, k);
                    a2s_append_str(tx, v);
                }
            }
            ::sendto(fd, tx.data(), tx.size(), 0, reinterpret_cast<sockaddr*>(&peer), peer_len);
        }
    }
}

void start_a2s_responder(uint16_t port) {
    if (port == 0 || g_gs.a2s_fd >= 0) return;
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    timeval tv{};
    tv.tv_sec = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return;
    }
    g_gs.a2s_fd = fd;
    g_gs.a2s_stop.store(false);
    g_gs.a2s_thread = std::thread(a2s_responder_loop, fd);
}

void* resolve_interface(const char* version) {
    if (!version) return nullptr;
    std::string v(version);
    if (v.rfind("SteamClient", 0) == 0) return &g_sentinel_client;
    if (v.rfind("SteamGameServerStats", 0) == 0) return &g_sentinel_gs_stats;
    if (v.rfind("SteamGameServer", 0) == 0) return &g_sentinel_gameserver;
    if (v.rfind("STEAMUGC_", 0) == 0) return &g_sentinel_ugc;
    if (v.rfind("SteamUtils", 0) == 0) return &g_sentinel_utils;
    if (v.rfind("STEAMINVENTORY_", 0) == 0) return &g_sentinel_inventory;
    if (v.rfind("SteamNetworkingSockets", 0) == 0) return SteamNetworkingSockets();
    if (v.rfind("SteamNetworkingUtils", 0) == 0) return SteamNetworkingUtils();
    if (v.rfind("SteamNetworking", 0) == 0) return &g_sentinel_networking;
    if (v.rfind("STEAMHTTP_", 0) == 0) return &g_sentinel_http;
    return nullptr;
}

} // namespace

// ==================== Lifecycle & Interface Access ====================

STEAM_EXPORT bool SteamInternal_GameServer_Init(
    uint32_t unIP,
    uint16_t usPort,
    uint16_t usGamePort,
    uint16_t usQueryPort,
    int32_t eServerMode,
    const char* pchVersionString) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    steamcore::HttpClient::global_init();

    g_gs.appid = detect_appid();
    g_gs.bind_ip = unIP;
    g_gs.game_port = usGamePort ? usGamePort : usPort;
    g_gs.query_port = usQueryPort;
    if (!std::getenv("STEAM_ICE_PORT_MIN")) {
        if (const char* rng = std::getenv("STEAM_ICE_PORT_RANGE")) {
            int a = 0, b = 0;
            if (std::sscanf(rng, "%d-%d", &a, &b) == 2 && a > 0 && b >= a && b <= 65535) {
                char buf1[16], buf2[16];
                std::snprintf(buf1, sizeof(buf1), "%d", a);
                std::snprintf(buf2, sizeof(buf2), "%d", b);
                setenv("STEAM_ICE_PORT_MIN", buf1, 0);
                setenv("STEAM_ICE_PORT_MAX", buf2, 0);
            }
        }
    }
    g_gs.server_mode = eServerMode;
    g_gs.version_string = pchVersionString ? pchVersionString : "";

    if (!g_gs.gns_initialized) {
        SteamDatagramErrMsg errMsg{};
        if (GameNetworkingSockets_Init(nullptr, errMsg)) {
            g_gs.gns_initialized = true;
            if (auto* utils = SteamNetworkingUtils()) {
                utils->SetDebugOutputFunction(
                    steamcore::steam_debug_enabled()
                        ? k_ESteamNetworkingSocketsDebugOutputType_Verbose
                        : k_ESteamNetworkingSocketsDebugOutputType_Error,
                    on_gns_debug_output);
                if (steamcore::steam_debug_enabled()) {
                    utils->SetGlobalConfigValueInt32(
                        k_ESteamNetworkingConfig_LogLevel_P2PRendezvous,
                        k_ESteamNetworkingSocketsDebugOutputType_Verbose);
                }
                utils->SetGlobalConfigValueInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2);
                int32_t ice_flags = k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_Private
                                  | k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_Public;
                const char* turn_srv = std::getenv("STEAM_TURN_SERVER");
                if (!turn_srv || !*turn_srv) turn_srv = std::getenv("STEAM_TURN_SERVERS");
                if (turn_srv && *turn_srv) {
                    ice_flags |= k_nSteamNetworkingConfig_P2P_Transport_ICE_Enable_Relay;
                    utils->SetGlobalConfigValueString(k_ESteamNetworkingConfig_P2P_TURN_ServerList, turn_srv);
                    const char* turn_user = std::getenv("STEAM_TURN_USER");
                    if (!turn_user || !*turn_user) turn_user = std::getenv("STEAM_TURN_USERS");
                    if (turn_user && *turn_user) {
                        utils->SetGlobalConfigValueString(k_ESteamNetworkingConfig_P2P_TURN_UserList, turn_user);
                    }
                    const char* turn_pass = std::getenv("STEAM_TURN_PASS");
                    if (!turn_pass || !*turn_pass) turn_pass = std::getenv("STEAM_TURN_PASSES");
                    if (turn_pass && *turn_pass) {
                        utils->SetGlobalConfigValueString(k_ESteamNetworkingConfig_P2P_TURN_PassList, turn_pass);
                    }
                    if (steamcore::steam_debug_enabled()) {
                        std::fprintf(stderr, "[libsteam_api-arm64][P2P] Custom TURN relay enabled: %s\n", turn_srv);
                    }
                }
                utils->SetGlobalConfigValueInt32(
                    k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable,
                    ice_flags);
                const char* stun_srv = std::getenv("STEAM_STUN_SERVERS");
                if (!stun_srv || !*stun_srv) {
                    stun_srv = "stun:stun.l.google.com:19302,stun:stun1.l.google.com:19302,stun:stun.cloudflare.com:3478";
                }
                utils->SetGlobalConfigValueString(
                    k_ESteamNetworkingConfig_P2P_STUN_ServerList,
                    stun_srv);
                utils->SetGlobalConfigValuePtr(
                    k_ESteamNetworkingConfig_Callback_CreateConnectionSignaling,
                    reinterpret_cast<void*>(&on_gns_create_connection_signaling));
                utils->SetGlobalCallback_SteamNetConnectionStatusChanged(on_gns_connection_status_changed);
            }
        } else {
            std::fprintf(stderr, "[libsteam_api-arm64] GameNetworkingSockets_Init failed: %s\n", errMsg);
        }
    }

    g_gs.shutting_down.store(false);
    g_gs.want_logged_on.store(false);
    g_gs.reconnecting.store(false);
    g_gs.cm = std::make_unique<steamcore::SteamCMClient>();
    g_gs.cm->set_ticket_auth_callback([](const steamcore::SteamCMClient::TicketAuthResult& res) {
        ValidateAuthTicketResponse_t cb{};
        cb.m_SteamID = res.steamid;
        cb.m_eAuthSessionResponse = static_cast<int32_t>(res.auth_session_response);
        cb.m_OwnerSteamID = res.owner_steamid ? res.owner_steamid : res.steamid;
        g_gs.push_callback(ValidateAuthTicketResponse_t::k_iCallback, &cb, sizeof(cb));
    });
    g_gs.cm->set_disconnect_callback([](const std::string& reason) {
        if (reason == "LoggedInElsewhere") {
            g_gs.want_logged_on.store(false);
            g_gs.logged_on.store(false);
            g_gs.vac_secure.store(false);
            std::fprintf(stderr, "[libsteam_api-arm64][CM] Disconnected: GSLT is logged in elsewhere — auto-reconnect paused.\n");
            return;
        }
        if (steamcore::steam_debug_enabled()) {
            std::fprintf(stderr, "[libsteam_api-arm64][CM] Unexpected disconnect (%s) — scheduling auto-reconnect\n",
                         reason.c_str());
        }
        schedule_gs_reconnect();
    });
    g_gs.cm->set_p2p_signal_callback([](uint64_t /*src_steamid*/, uint32_t /*appid*/, const std::vector<uint8_t>& rendezvous) {
        auto* sns = SteamNetworkingSockets();
        if (!sns || rendezvous.empty()) return;
        sns->ReceivedP2PCustomSignal(rendezvous.data(), static_cast<int>(rendezvous.size()), &g_p2p_recv_ctx);
    });
    g_gs.cm->set_gs_status_callback([](bool is_secure, bool /*is_valveds*/) {
        g_gs.vac_secure.store(is_secure);
        if (steamcore::steam_debug_enabled()) std::fprintf(stderr, "[libsteam_api-arm64][VAC] Steam CM policy response: VAC %s\n",
                     is_secure ? "SECURE (activated)" : "INSECURE");
        GSPolicyResponse_t pol{};
        pol.m_bSecure = is_secure ? 1 : 0;
        g_gs.push_callback(GSPolicyResponse_t::k_iCallback, &pol, sizeof(pol));
    });

    start_a2s_responder(g_gs.query_port);
    g_gs.initialized = true;
    if (steamcore::steam_debug_enabled()) std::fprintf(
        stderr,
        "[libsteam_api-arm64] Native ARM64 GameServer_Init OK (AppID=%u, usPort=%u, GamePort=%u, QueryPort=%u, Mode=%d, Ver='%s')\n",
        g_gs.appid,
        usPort,
        g_gs.game_port,
        g_gs.query_port,
        eServerMode,
        g_gs.version_string.c_str());
    return true;
}

STEAM_EXPORT void SteamGameServer_Shutdown() {
    g_gs.shutting_down.store(true);
    g_gs.want_logged_on.store(false);
    g_gs.a2s_stop.store(true);
    if (g_gs.a2s_fd >= 0) {
        ::shutdown(g_gs.a2s_fd, SHUT_RDWR);
        ::close(g_gs.a2s_fd);
        g_gs.a2s_fd = -1;
    }
    if (g_gs.a2s_thread.joinable()) g_gs.a2s_thread.join();
    if (g_gs.cm) {
        g_gs.cm->disconnect();
    }
    {
        std::lock_guard<std::mutex> lk(g_gs.ugc_cm_mu);
        if (g_gs.ugc_cm) {
            g_gs.ugc_cm->disconnect();
            g_gs.ugc_cm.reset();
        }
    }
    g_gs.join_workers();
    g_gs.cm.reset();
    g_gs.logged_on.store(false);
    if (g_gs.gns_initialized) {
        GameNetworkingSockets_Kill();
        g_gs.gns_initialized = false;
    }
    g_gs.initialized = false;
}

STEAM_EXPORT void SteamGameServer_RunCallbacks() {
    if (g_gs.gns_initialized && SteamNetworkingSockets()) {
        SteamNetworkingSockets()->RunCallbacks();
    }
}

STEAM_EXPORT void SteamGameServer_ReleaseCurrentThreadMemory() {}
STEAM_EXPORT bool SteamGameServer_BSecure() { return g_gs.vac_secure.load(); }
STEAM_EXPORT uint64_t SteamGameServer_GetSteamID() { return g_gs.cm ? g_gs.cm->steamid() : 0; }
STEAM_EXPORT int32_t SteamGameServer_GetHSteamPipe() { return g_gs.initialized ? 1 : 0; }
STEAM_EXPORT int32_t SteamGameServer_GetHSteamUser() { return g_gs.initialized ? 1 : 0; }

STEAM_EXPORT void* SteamInternal_CreateInterface(const char* ver) { return resolve_interface(ver); }
STEAM_EXPORT void* SteamInternal_FindOrCreateGameServerInterface(int32_t, const char* ver) { return resolve_interface(ver); }
STEAM_EXPORT void* SteamInternal_FindOrCreateUserInterface(int32_t, const char* ver) { return resolve_interface(ver); }
STEAM_EXPORT void* SteamInternal_ContextInit(void* p) { return p; }

STEAM_EXPORT void* SteamAPI_SteamGameServer_v015() { return &g_sentinel_gameserver; }
STEAM_EXPORT void* SteamAPI_SteamGameServerUGC_v017() { return &g_sentinel_ugc; }
STEAM_EXPORT void* SteamAPI_SteamGameServerUtils_v010() { return &g_sentinel_utils; }
STEAM_EXPORT void* SteamAPI_SteamGameServerInventory_v003() { return &g_sentinel_inventory; }
STEAM_EXPORT void* SteamAPI_SteamGameServerNetworking_v006() { return &g_sentinel_networking; }
STEAM_EXPORT void* SteamAPI_SteamGameServerStats_v001() { return &g_sentinel_gs_stats; }
STEAM_EXPORT void* SteamAPI_SteamGameServerHTTP_v003() { return &g_sentinel_http; }
STEAM_EXPORT void* SteamAPI_SteamGameServerNetworkingSockets_SteamAPI_v012() { return SteamNetworkingSockets(); }
STEAM_EXPORT void* SteamAPI_SteamNetworkingSockets_SteamAPI_v012() { return SteamNetworkingSockets(); }
STEAM_EXPORT void* SteamAPI_SteamNetworkingUtils_SteamAPI_v004() { return SteamNetworkingUtils(); }

// ISteamClient getters used by Steamworks.NET CSteamGameServerAPIContext
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamGameServer(void*, int32_t, int32_t, const char* v) { return resolve_interface(v); }
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamGameServerStats(void*, int32_t, int32_t, const char* v) { return resolve_interface(v); }
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamUtils(void*, int32_t, const char* v) { return resolve_interface(v); }
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamNetworking(void*, int32_t, int32_t, const char* v) { return resolve_interface(v); }
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamHTTP(void*, int32_t, int32_t, const char* v) { return resolve_interface(v); }
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamInventory(void*, int32_t, int32_t, const char* v) { return resolve_interface(v); }
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamUGC(void*, int32_t, int32_t, const char* v) { return resolve_interface(v); }
STEAM_EXPORT void* SteamAPI_ISteamClient_GetISteamGenericInterface(void*, int32_t, int32_t, const char* v) { return resolve_interface(v); }

// ==================== ManualDispatch ====================

STEAM_EXPORT void SteamAPI_ManualDispatch_Init() {
    g_gs.manual_dispatch = true;
}

STEAM_EXPORT void SteamAPI_ManualDispatch_RunFrame(int32_t) {
    if (g_gs.gns_initialized && SteamNetworkingSockets()) {
        SteamNetworkingSockets()->RunCallbacks();
    }
}

STEAM_EXPORT bool SteamAPI_ManualDispatch_GetNextCallback(int32_t, CallbackMsg_t* pCallbackMsg) {
    if (!pCallbackMsg) return false;
    std::lock_guard<std::mutex> lk(g_gs.cb_mu);
    if (g_gs.cb_queue.empty()) return false;
    g_gs.current_cb = std::move(g_gs.cb_queue.front());
    g_gs.cb_queue.pop_front();
    g_gs.has_current_cb = true;

    g_gs.current_cb_connected_conn = 0;
    if (g_gs.current_cb.callback_id == SteamNetConnectionStatusChangedCallback_t::k_iCallback &&
        g_gs.current_cb.data.size() >= sizeof(SteamNetConnectionStatusChangedCallback_t)) {
        const auto* st = reinterpret_cast<const SteamNetConnectionStatusChangedCallback_t*>(g_gs.current_cb.data.data());
        if (st->m_info.m_eState == k_ESteamNetworkingConnectionState_Connected) {
            g_gs.current_cb_connected_conn = st->m_hConn;
        } else if (st->m_info.m_eState == k_ESteamNetworkingConnectionState_None ||
                   st->m_info.m_eState == k_ESteamNetworkingConnectionState_ClosedByPeer ||
                   st->m_info.m_eState == k_ESteamNetworkingConnectionState_ProblemDetectedLocally) {
            std::lock_guard<std::mutex> rlk(g_gs.gns_ready_mu);
            g_gs.gns_ready_conns.erase(st->m_hConn);
        }
    }
    pCallbackMsg->m_hSteamUser = g_gs.current_cb.user;
    pCallbackMsg->m_iCallback = g_gs.current_cb.callback_id;
    pCallbackMsg->m_pubParam = g_gs.current_cb.data.empty() ? nullptr : g_gs.current_cb.data.data();
    pCallbackMsg->m_cubParam = static_cast<int32_t>(g_gs.current_cb.data.size());
    return true;
}

STEAM_EXPORT bool steam_api_is_conn_ready_for_recv(uint32_t hConn) {
    std::lock_guard<std::mutex> lk(g_gs.gns_ready_mu);
    return g_gs.gns_ready_conns.count(hConn) > 0;
}

STEAM_EXPORT void SteamAPI_ManualDispatch_FreeLastCallback(int32_t) {
    uint32_t ready_h = 0;
    {
        std::lock_guard<std::mutex> lk(g_gs.cb_mu);
        ready_h = g_gs.current_cb_connected_conn;
        g_gs.current_cb_connected_conn = 0;
        g_gs.current_cb.data.clear();
        g_gs.has_current_cb = false;
    }
    if (ready_h != 0) {
        std::lock_guard<std::mutex> rlk(g_gs.gns_ready_mu);
        g_gs.gns_ready_conns.insert(ready_h);
        if (steamcore::steam_debug_enabled()) {
            std::fprintf(stderr, "[libsteam_api-arm64][GNS] Conn h=%u Connected callback delivered -> recv unlocked\n", ready_h);
        }
    }
}

STEAM_EXPORT bool SteamAPI_ManualDispatch_GetAPICallResult(
    int32_t,
    uint64_t hSteamAPICall,
    void* pCallback,
    int32_t cubCallback,
    int32_t iCallbackExpected,
    bool* pbFailed) {
    std::lock_guard<std::mutex> lk(g_gs.cb_mu);
    auto it = g_gs.api_calls.find(hSteamAPICall);
    if (it == g_gs.api_calls.end()) return false;
    if (pbFailed) *pbFailed = it->second.failed;
    if (pCallback && cubCallback > 0 && !it->second.data.empty()) {
        size_t n = std::min<size_t>(static_cast<size_t>(cubCallback), it->second.data.size());
        std::memcpy(pCallback, it->second.data.data(), n);
    }
    g_gs.api_calls.erase(it);
    return true;
}

STEAM_EXPORT void SteamAPI_SetTryCatchCallbacks(bool) {}
STEAM_EXPORT bool SteamAPI_Init() { return false; }
STEAM_EXPORT void SteamAPI_RunCallbacks() {}
STEAM_EXPORT void SteamAPI_Shutdown() {}

// ==================== ISteamGameServer ====================

STEAM_EXPORT void SteamAPI_ISteamGameServer_SetProduct(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.product = s ? s : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetGameDescription(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.game_desc = s ? s : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetModDir(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.mod_dir = s ? s : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetDedicatedServer(void*, bool b) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.dedicated = b;
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetMaxPlayerCount(void*, int32_t c) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.max_players = c;
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetBotPlayerCount(void*, int32_t c) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.bot_players = c;
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetServerName(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.server_name = s ? s : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetMapName(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.map_name = s ? s : "";
    g_gs.map_name_set.store(true);
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetPasswordProtected(void*, bool b) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.password_protected = b;
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetSpectatorPort(void*, uint16_t) {}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetSpectatorServerName(void*, const char*) {}
STEAM_EXPORT void SteamAPI_ISteamGameServer_ClearAllKeyValues(void*) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.kv_rules.clear();
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetKeyValue(void*, const char* k, const char* v) {
    if (!k) return;
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.kv_rules[k] = v ? v : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetGameTags(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.game_tags = s ? s : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetGameData(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.game_data = s ? s : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetRegion(void*, const char* s) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.region = s ? s : "";
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_SetAdvertiseServerActive(void*, bool b) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.advertise = b;
}

STEAM_EXPORT void SteamAPI_ISteamGameServer_LogOnAnonymous(void*) {
    uint32_t appid = g_gs.appid;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        g_gs.logon_anonymous = true;
        g_gs.logon_token.clear();
    }
    g_gs.want_logged_on.store(false);
    g_gs.spawn_worker([appid]() {
        std::string err;
        bool ok = g_gs.cm && g_gs.cm->connect(&err) && g_gs.cm->login_anonymous_gameserver(appid, &err);
        if (ok) {
            g_gs.want_logged_on.store(true);
            g_gs.logged_on.store(true);
            if (steamcore::steam_debug_enabled()) std::fprintf(
                stderr,
                "[libsteam_api-arm64] Native Steam CM GameServer logon OK (SteamID=%llu, CellID=%u)\n",
                static_cast<unsigned long long>(g_gs.cm->steamid()),
                g_gs.cm->cell_id());
            install_valve_networking_cert(appid);
            {
                std::lock_guard<std::mutex> lk(g_gs.mu);
                // EServerFlags: Active(1) | Secure(2 if Mode==3) | Dedicated(4) | Linux(8)
                uint32_t gs_flags = 13u | (g_gs.server_mode == 3 ? 2u : 0u);
                g_gs.cm->send_gs_server_type(
                    appid, gs_flags, g_gs.game_port, g_gs.query_port,
                    g_gs.mod_dir.empty() ? "unturned" : g_gs.mod_dir,
                    g_gs.version_string.empty() ? "1.0.0.0" : g_gs.version_string);
            }
            SteamServersConnected_t conn{};
            g_gs.push_callback(SteamServersConnected_t::k_iCallback, &conn, 1);
        } else {
            g_gs.want_logged_on.store(false);
            if (g_gs.cm) g_gs.cm->disconnect();
            std::fprintf(stderr, "[libsteam_api-arm64] LogOnAnonymous failed: %s\n", err.c_str());
            SteamServerConnectFailure_t fail{};
            fail.m_eResult = 2; // k_EResultFail
            fail.m_bStillRetrying = 0;
            g_gs.push_callback(SteamServerConnectFailure_t::k_iCallback, &fail, sizeof(fail));
        }
    });
}

STEAM_EXPORT void SteamAPI_ISteamGameServer_LogOn(void*, const char* token) {
    std::string tok = token ? token : "";
    if (tok.empty()) {
        SteamAPI_ISteamGameServer_LogOnAnonymous(nullptr);
        return;
    }
    uint32_t appid = g_gs.appid;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        g_gs.logon_anonymous = false;
        g_gs.logon_token = tok;
    }
    g_gs.want_logged_on.store(false);
    g_gs.spawn_worker([appid, tok]() {
        std::string err;
        bool ok = g_gs.cm && g_gs.cm->connect(&err) && g_gs.cm->login_gameserver_token(appid, tok, &err);
        if (ok) {
            g_gs.want_logged_on.store(true);
            g_gs.logged_on.store(true);
            if (steamcore::steam_debug_enabled()) std::fprintf(
                stderr,
                "[libsteam_api-arm64] Native Steam CM GameServer GSLT logon OK (SteamID=%llu, CellID=%u)\n",
                static_cast<unsigned long long>(g_gs.cm->steamid()),
                g_gs.cm->cell_id());
            install_valve_networking_cert(appid);
            {
                std::lock_guard<std::mutex> lk(g_gs.mu);
                // EServerFlags: Active(1) | Secure(2 if Mode==3) | Dedicated(4) | Linux(8)
                uint32_t gs_flags = 13u | (g_gs.server_mode == 3 ? 2u : 0u);
                g_gs.cm->send_gs_server_type(
                    appid, gs_flags, g_gs.game_port, g_gs.query_port,
                    g_gs.mod_dir.empty() ? "unturned" : g_gs.mod_dir,
                    g_gs.version_string.empty() ? "1.0.0.0" : g_gs.version_string);
            }
            SteamServersConnected_t conn{};
            g_gs.push_callback(SteamServersConnected_t::k_iCallback, &conn, 1);
        } else {
            g_gs.want_logged_on.store(false);
            if (g_gs.cm) g_gs.cm->disconnect();
            std::fprintf(stderr, "[libsteam_api-arm64] LogOn(GSLT) failed: %s\n", err.c_str());
            SteamServerConnectFailure_t fail{};
            fail.m_eResult = 2;
            fail.m_bStillRetrying = 0;
            g_gs.push_callback(SteamServerConnectFailure_t::k_iCallback, &fail, sizeof(fail));
        }
    });
}

STEAM_EXPORT void SteamAPI_ISteamGameServer_LogOff(void*) {
    g_gs.want_logged_on.store(false);
    g_gs.logged_on.store(false);
    g_gs.vac_secure.store(false);
    if (g_gs.cm) g_gs.cm->disconnect();
    SteamServersDisconnected_t d{};
    d.m_eResult = 1;
    g_gs.push_callback(SteamServersDisconnected_t::k_iCallback, &d, sizeof(d));
}

STEAM_EXPORT bool SteamAPI_ISteamGameServer_BLoggedOn(void*) {
    return g_gs.logged_on.load() && g_gs.cm && g_gs.cm->is_connected() && g_gs.cm->is_logged_in();
}
STEAM_EXPORT bool SteamAPI_ISteamGameServer_BSecure(void*) { return g_gs.vac_secure.load(); }
STEAM_EXPORT uint64_t SteamAPI_ISteamGameServer_GetSteamID(void*) {
    uint64_t sid = g_gs.cm ? g_gs.cm->steamid() : 0;
    if (sid != 0 && g_gs.map_name_set.load()) {
        static std::atomic<bool> warned{false};
        const char* turn_srv = std::getenv("STEAM_TURN_SERVER");
        if (!turn_srv || !*turn_srv) turn_srv = std::getenv("STEAM_TURN_SERVERS");
        const char* ice_rng = std::getenv("STEAM_ICE_PORT_RANGE");
        const char* ice_min = std::getenv("STEAM_ICE_PORT_MIN");
        if ((!turn_srv || !*turn_srv) && (!ice_rng || !*ice_rng) && (!ice_min || !*ice_min)) {
            if (!warned.exchange(true)) {
                std::fprintf(stdout,
                    "\033[1;33m[WARNING] Server Code will not work because no custom TURN relay is configured.\n"
                    "          Set STEAM_TURN_SERVER (and STEAM_TURN_USER / STEAM_TURN_PASS) for zero-port-forwarding Server Codes,\n"
                    "          or set STEAM_ICE_PORT_RANGE=<min>-<max> if using open UDP ports.\033[0m\n");
                std::fflush(stdout);
            }
        }
    }
    return sid;
}
STEAM_EXPORT bool SteamAPI_ISteamGameServer_WasRestartRequested(void*) { return false; }

STEAM_EXPORT int32_t SteamAPI_ISteamGameServer_BeginAuthSession(
    void*,
    const void* pAuthTicket,
    int32_t cbAuthTicket,
    uint64_t steamID) {
    if (!pAuthTicket || cbAuthTicket <= 0 || !g_gs.cm || !g_gs.logged_on.load()) {
        return 1; // k_EBeginAuthSessionResultInvalidTicket
    }
    const auto* bytes = static_cast<const uint8_t*>(pAuthTicket);
    // Compute ticket_crc over the authTicket header (gc_token + session_header, before appOwnershipTicket),
    // matching what Steam clients register in their ClientAuthList!
    size_t crc_len = static_cast<size_t>(cbAuthTicket);
    if (cbAuthTicket >= 8) {
        uint32_t gc_len = 0;
        std::memcpy(&gc_len, bytes, 4);
        if (4u + gc_len + 4u <= static_cast<size_t>(cbAuthTicket)) {
            uint32_t sess_len = 0;
            std::memcpy(&sess_len, bytes + 4u + gc_len, 4);
            if (8u + gc_len + sess_len <= static_cast<size_t>(cbAuthTicket)) {
                crc_len = 8u + gc_len + sess_len;
            }
        }
    }
    uint32_t crc = steamcore::crc32_bytes(bytes, crc_len);
    if (steamcore::steam_debug_enabled()) std::fprintf(
        stderr,
        "[libsteam_api-arm64][Auth] BeginAuthSession steamid=%llu cbTicket=%d authHdrLen=%zu crc=0x%08x\n",
        static_cast<unsigned long long>(steamID),
        cbAuthTicket,
        crc_len,
        crc);

    std::vector<steamcore::SteamCMClient::AuthTicketEntry> list;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        ActiveAuthTicket entry;
        entry.steamid = steamID;
        entry.crc = crc;
        entry.ticket.assign(bytes, bytes + crc_len); // Valve SendAuthList sends only the authHdrLen (52-byte) slice!
        g_gs.active_tickets[steamID] = std::move(entry);
        for (const auto& [sid, t] : g_gs.active_tickets) {
            steamcore::SteamCMClient::AuthTicketEntry e;
            e.steamid = sid;
            e.appid = g_gs.appid;
            e.ticket_crc = t.crc;
            e.ticket = t.ticket;
            list.push_back(std::move(e));
        }
    }

    std::string auth_err;
    if (!g_gs.cm->is_connected() || !g_gs.cm->is_logged_in()) {
        std::fprintf(stderr, "[libsteam_api-arm64][Auth] WARNING: GameServer CM not connected during BeginAuthSession — triggering reconnect\n");
        schedule_gs_reconnect();
        return 1;
    }
    if (!g_gs.cm->send_client_auth_list({g_gs.appid}, list, &auth_err)) {
        std::fprintf(stderr, "[libsteam_api-arm64][Auth] send_client_auth_list failed: %s\n", auth_err.c_str());
    }
    return 0; // k_EBeginAuthSessionResultOK (real validation result arrives via ValidateAuthTicketResponse_t from CM)
}

STEAM_EXPORT void SteamAPI_ISteamGameServer_EndAuthSession(void*, uint64_t steamID) {
    std::vector<steamcore::SteamCMClient::AuthTicketEntry> list;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        g_gs.active_tickets.erase(steamID);
        g_gs.players.erase(steamID);
        for (const auto& [sid, t] : g_gs.active_tickets) {
            steamcore::SteamCMClient::AuthTicketEntry e;
            e.steamid = sid;
            e.appid = g_gs.appid;
            e.ticket_crc = t.crc;
            e.ticket = t.ticket;
            list.push_back(std::move(e));
        }
    }
    if (g_gs.cm && g_gs.logged_on.load()) {
        g_gs.cm->send_client_auth_list({g_gs.appid}, list);
    }
}

STEAM_EXPORT uint32_t SteamAPI_ISteamGameServer_GetAuthSessionTicket(void*, void*, int32_t, uint32_t* pcb, void*) {
    if (pcb) *pcb = 0;
    return 0;
}
STEAM_EXPORT void SteamAPI_ISteamGameServer_CancelAuthTicket(void*, uint32_t) {}
STEAM_EXPORT int32_t SteamAPI_ISteamGameServer_UserHasLicenseForApp(void*, uint64_t, uint32_t) {
    return 0; // Unturned (304930) is free-to-play; real auth checked via BeginAuthSession CM response
}
STEAM_EXPORT bool SteamAPI_ISteamGameServer_RequestUserGroupStatus(void*, uint64_t, uint64_t) { return false; }
STEAM_EXPORT void SteamAPI_ISteamGameServer_GetGameplayStats(void*) {}
STEAM_EXPORT uint64_t SteamAPI_ISteamGameServer_GetServerReputation(void*) { return 0; }

// Helper for box64 x86_64 sret wrapper + native AAPCS64 symbol
STEAM_EXPORT void SteamAPI_ISteamGameServer_GetPublicIP_Out(void*, ::SteamIPAddress_t* out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->m_eType = k_ESteamIPTypeIPv4;
    out->m_unIPv4 = g_gs.bind_ip;
}
STEAM_EXPORT ::SteamIPAddress_t SteamAPI_ISteamGameServer_GetPublicIP(void* self) {
    ::SteamIPAddress_t ip{};
    SteamAPI_ISteamGameServer_GetPublicIP_Out(self, &ip);
    return ip;
}

STEAM_EXPORT bool SteamAPI_ISteamGameServer_HandleIncomingPacket(void*, const void*, int32_t, uint32_t, uint16_t) { return false; }
STEAM_EXPORT int32_t SteamAPI_ISteamGameServer_GetNextOutgoingPacket(void*, void*, int32_t, uint32_t*, uint16_t*) { return 0; }
STEAM_EXPORT uint64_t SteamAPI_ISteamGameServer_AssociateWithClan(void*, uint64_t) { return 0; }
STEAM_EXPORT uint64_t SteamAPI_ISteamGameServer_ComputeNewPlayerCompatibility(void*, uint64_t) { return 0; }
STEAM_EXPORT bool SteamAPI_ISteamGameServer_SendUserConnectAndAuthenticate_DEPRECATED(void*, uint32_t, const void*, uint32_t, uint64_t*) { return false; }
STEAM_EXPORT uint64_t SteamAPI_ISteamGameServer_CreateUnauthenticatedUserConnection(void*) { return 0; }
STEAM_EXPORT void SteamAPI_ISteamGameServer_SendUserDisconnect_DEPRECATED(void*, uint64_t) {}
STEAM_EXPORT bool SteamAPI_ISteamGameServer_BUpdateUserData(void*, uint64_t steamID, const char* name, uint32_t score) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.players[steamID] = {name ? name : "", score};
    return true;
}

// ==================== ISteamUGC (Workshop) ====================

STEAM_EXPORT bool SteamAPI_ISteamUGC_BInitWorkshopForGameServer(void*, uint32_t depot_id, const char* folder) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.workshop_depot_id = depot_id;
    g_gs.workshop_dir = folder ? std::filesystem::path(folder) : std::filesystem::current_path();
    std::error_code ec;
    std::filesystem::create_directories(g_gs.workshop_dir, ec);
    return true;
}

STEAM_EXPORT uint64_t SteamAPI_ISteamUGC_CreateQueryUGCDetailsRequest(void*, const uint64_t* ids, uint32_t count) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    uint64_t h = g_gs.next_ugc_handle++;
    UgcQueryState q;
    if (ids && count > 0) q.requested_ids.assign(ids, ids + count);
    g_gs.ugc_queries[h] = std::move(q);
    return h;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_SetReturnKeyValueTags(void*, uint64_t h, bool b) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end()) return false;
    it->second.return_kv_tags = b;
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_SetReturnChildren(void*, uint64_t h, bool b) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end()) return false;
    it->second.return_children = b;
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_SetAllowCachedResponse(void*, uint64_t, uint32_t) { return true; }

STEAM_EXPORT uint64_t SteamAPI_ISteamUGC_SendQueryUGCRequest(void*, uint64_t h) {
    uint64_t api_call = g_gs.next_api_call.fetch_add(1);
    std::vector<uint64_t> ids;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        auto it = g_gs.ugc_queries.find(h);
        if (it != g_gs.ugc_queries.end()) ids = it->second.requested_ids;
    }
    uint32_t appid = g_gs.appid;
    g_gs.spawn_worker([api_call, h, ids, appid]() {
        std::vector<steamcore::PublishedFileInfo> results;
        bool ok = false;
        std::string err;
        {
            // Isolated anonymous CM: never touches g_gs.cm (GameServer GSLT auth session)!
            std::lock_guard<std::mutex> clk(g_gs.ugc_cm_mu);
            if (ensure_ugc_cm_locked(&err)) {
                ok = g_gs.ugc_cm->get_published_file_details_batch(ids, appid, results, &err);
                if (!ok) {
                    // Retry once on a fresh anonymous CM connection
                    g_gs.ugc_cm.reset();
                    if (ensure_ugc_cm_locked(&err)) {
                        ok = g_gs.ugc_cm->get_published_file_details_batch(ids, appid, results, &err);
                    }
                }
            }
        }
        if (!ok) {
            std::fprintf(stderr, "[libsteam_api-arm64][UGC] Query for %zu item(s) failed: %s\n",
                         ids.size(), err.c_str());
        } else {
            if (steamcore::steam_debug_enabled()) std::fprintf(stderr, "[libsteam_api-arm64][UGC] Query for %zu item(s) returned %zu result(s)\n",
                         ids.size(), results.size());
        }
        {
            std::lock_guard<std::mutex> lk(g_gs.mu);
            auto it = g_gs.ugc_queries.find(h);
            if (it != g_gs.ugc_queries.end()) it->second.results = results;
            for (const auto& r : results) {
                if (r.publishedfileid != 0 && r.result == 1) {
                    g_gs.ugc_details_cache[r.publishedfileid] = r;
                }
            }
        }
        SteamUGCQueryCompleted_t res{};
        res.m_handle = h;
        res.m_eResult = ok ? 1 : 2; // k_EResultOK / k_EResultFail
        res.m_unNumResultsReturned = static_cast<uint32_t>(results.size());
        res.m_unTotalMatchingResults = static_cast<uint32_t>(results.size());
        g_gs.complete_api_call(api_call, SteamUGCQueryCompleted_t::k_iCallback, &res, sizeof(res), !ok);
    });
    return api_call;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetQueryUGCResult(void*, uint64_t h, uint32_t index, SteamUGCDetails_t* pDetails) {
    if (!pDetails) return false;
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return false;
    const auto& src = it->second.results[index];
    std::memset(pDetails, 0, sizeof(*pDetails));
    pDetails->m_nPublishedFileId = src.publishedfileid;
    pDetails->m_eResult = static_cast<int32_t>(src.result ? src.result : 1);
    pDetails->m_eFileType = static_cast<int32_t>(src.file_type);
    pDetails->m_nConsumerAppID = src.consumer_appid ? src.consumer_appid : g_gs.appid;
    pDetails->m_nCreatorAppID = src.creator_appid ? src.creator_appid : pDetails->m_nConsumerAppID;
    std::strncpy(pDetails->m_rgchTitle, src.title.c_str(), sizeof(pDetails->m_rgchTitle) - 1);
    std::strncpy(pDetails->m_rgchDescription, src.description.c_str(), sizeof(pDetails->m_rgchDescription) - 1);
    pDetails->m_ulSteamIDOwner = src.creator;
    pDetails->m_rtimeCreated = src.time_created;
    pDetails->m_rtimeUpdated = src.time_updated;
    pDetails->m_eVisibility = static_cast<int32_t>(src.visibility);
    pDetails->m_bBanned = src.banned ? 1 : 0;
    pDetails->m_bAcceptedForUse = src.workshop_accepted ? 1 : 0;
    std::string joined_tags;
    for (size_t i = 0; i < src.tags.size(); ++i) {
        if (i > 0) joined_tags.push_back(',');
        joined_tags += src.tags[i];
    }
    std::strncpy(pDetails->m_rgchTags, joined_tags.c_str(), sizeof(pDetails->m_rgchTags) - 1);
    pDetails->m_hFile = src.hcontent_file;
    pDetails->m_hPreviewFile = src.hcontent_preview;
    std::strncpy(pDetails->m_pchFileName, src.filename.c_str(), sizeof(pDetails->m_pchFileName) - 1);
    pDetails->m_nFileSize = static_cast<int32_t>(std::min<uint64_t>(src.file_size, 0x7FFFFFFFu));
    pDetails->m_nPreviewFileSize = static_cast<int32_t>(std::min<uint64_t>(src.preview_file_size, 0x7FFFFFFFu));
    std::strncpy(pDetails->m_rgchURL, src.url.c_str(), sizeof(pDetails->m_rgchURL) - 1);
    pDetails->m_unNumChildren = src.num_children ? src.num_children : static_cast<uint32_t>(src.children.size());
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetQueryUGCChildren(
    void*,
    uint64_t h,
    uint32_t index,
    uint64_t* pvecPublishedFileID,
    uint32_t cMaxEntries) {
    if (!pvecPublishedFileID) return false;
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return false;
    const auto& children = it->second.results[index].children;
    uint32_t n = std::min<uint32_t>(cMaxEntries, static_cast<uint32_t>(children.size()));
    for (uint32_t i = 0; i < n; ++i) {
        pvecPublishedFileID[i] = children[i];
    }
    return true;
}

STEAM_EXPORT uint32_t SteamAPI_ISteamUGC_GetQueryUGCNumKeyValueTags(void*, uint64_t h, uint32_t index) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return 0;
    return static_cast<uint32_t>(it->second.results[index].kvtags.size());
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetQueryUGCKeyValueTag(
    void*,
    uint64_t h,
    uint32_t index,
    uint32_t kv_index,
    char* pchKey,
    uint32_t cchKeySize,
    char* pchValue,
    uint32_t cchValueSize) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return false;
    const auto& kvs = it->second.results[index].kvtags;
    if (kv_index >= kvs.size()) return false;
    if (pchKey && cchKeySize > 0) {
        std::strncpy(pchKey, kvs[kv_index].first.c_str(), cchKeySize - 1);
        pchKey[cchKeySize - 1] = '\0';
    }
    if (pchValue && cchValueSize > 0) {
        std::strncpy(pchValue, kvs[kv_index].second.c_str(), cchValueSize - 1);
        pchValue[cchValueSize - 1] = '\0';
    }
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetQueryFirstUGCKeyValueTag(
    void*,
    uint64_t h,
    uint32_t index,
    const char* pchKey,
    char* pchValue,
    uint32_t cchValueSize) {
    if (!pchKey) return false;
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return false;
    for (const auto& kv : it->second.results[index].kvtags) {
        if (kv.first == pchKey) {
            if (pchValue && cchValueSize > 0) {
                std::strncpy(pchValue, kv.second.c_str(), cchValueSize - 1);
                pchValue[cchValueSize - 1] = '\0';
            }
            return true;
        }
    }
    return false;
}

STEAM_EXPORT uint32_t SteamAPI_ISteamUGC_GetQueryUGCNumTags(void*, uint64_t h, uint32_t index) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return 0;
    return static_cast<uint32_t>(it->second.results[index].tags.size());
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetQueryUGCTag(
    void*,
    uint64_t h,
    uint32_t index,
    uint32_t tag_index,
    char* pchValue,
    uint32_t cchValueSize) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return false;
    const auto& tags = it->second.results[index].tags;
    if (tag_index >= tags.size()) return false;
    if (pchValue && cchValueSize > 0) {
        std::strncpy(pchValue, tags[tag_index].c_str(), cchValueSize - 1);
        pchValue[cchValueSize - 1] = '\0';
    }
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetQueryUGCPreviewURL(
    void*,
    uint64_t h,
    uint32_t index,
    char* pchURL,
    uint32_t cchURLSize) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.ugc_queries.find(h);
    if (it == g_gs.ugc_queries.end() || index >= it->second.results.size()) return false;
    const auto& url = it->second.results[index].preview_url;
    if (url.empty()) return false;
    if (pchURL && cchURLSize > 0) {
        std::strncpy(pchURL, url.c_str(), cchURLSize - 1);
        pchURL[cchURLSize - 1] = '\0';
    }
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_ReleaseQueryUGCRequest(void*, uint64_t h) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    return g_gs.ugc_queries.erase(h) > 0;
}

STEAM_EXPORT uint32_t SteamAPI_ISteamUGC_GetItemState(void*, uint64_t pubid) {
    std::filesystem::path p;
    uint32_t appid = 0;
    uint32_t remote_updated = 0;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        if (g_gs.ugc_downloading.count(pubid) > 0) {
            return 16u | 32u; // k_EItemStateDownloading | k_EItemStateDownloadPending
        }
        p = g_gs.workshop_dir;
        appid = g_gs.appid;
        auto cit = g_gs.ugc_details_cache.find(pubid);
        if (cit != g_gs.ugc_details_cache.end()) {
            remote_updated = cit->second.time_updated;
        }
    }
    auto item_dir = p / "steamapps" / "workshop" / "content" / std::to_string(appid) / std::to_string(pubid);
    steamcore::WorkshopInstallMeta meta;
    if (!steamcore::read_workshop_meta(item_dir, meta)) {
        return 0; // k_EItemStateNone (missing or corrupt/legacy cache)
    }
    uint32_t state = 4u; // k_EItemStateInstalled
    if (remote_updated != 0 && meta.time_updated != 0 && remote_updated > meta.time_updated) {
        state |= 8u; // k_EItemStateNeedsUpdate
    }
    return state;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetItemInstallInfo(
    void*,
    uint64_t pubid,
    uint64_t* punSizeOnDisk,
    char* pchFolder,
    uint32_t cchFolderSize,
    uint32_t* punTimeStamp) {
    std::filesystem::path p;
    uint32_t appid = 0;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        p = g_gs.workshop_dir;
        appid = g_gs.appid;
    }
    auto item_dir = p / "steamapps" / "workshop" / "content" / std::to_string(appid) / std::to_string(pubid);
    steamcore::WorkshopInstallMeta meta;
    if (!steamcore::read_workshop_meta(item_dir, meta)) {
        return false;
    }
    if (pchFolder && cchFolderSize > 0) {
        std::strncpy(pchFolder, item_dir.string().c_str(), cchFolderSize - 1);
        pchFolder[cchFolderSize - 1] = '\0';
    }
    if (punSizeOnDisk) *punSizeOnDisk = meta.size_on_disk;
    if (punTimeStamp) *punTimeStamp = meta.time_updated ? meta.time_updated : static_cast<uint32_t>(std::time(nullptr));
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_GetItemDownloadInfo(
    void*,
    uint64_t,
    uint64_t* punBytesDownloaded,
    uint64_t* punBytesTotal) {
    if (punBytesDownloaded) *punBytesDownloaded = 0;
    if (punBytesTotal) *punBytesTotal = 0;
    return false;
}

STEAM_EXPORT bool SteamAPI_ISteamUGC_DownloadItem(void*, uint64_t pubid, bool) {
    std::filesystem::path wdir;
    uint32_t appid = 0;
    uint32_t depot_id = 0;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        wdir = g_gs.workshop_dir;
        appid = g_gs.appid;
        depot_id = g_gs.workshop_depot_id;
        g_gs.ugc_downloading.insert(pubid);
    }
    g_gs.spawn_worker([pubid, wdir, appid, depot_id]() {
        bool ok = false;
        std::string err;
        // Dedicated ephemeral anonymous SteamCMClient for Workshop depot download:
        // completely isolated from g_gs.cm (GameServer GSLT auth session) and from concurrent UGC queries.
        steamcore::SteamCMClient dl_cm;
        if (dl_cm.connect(&err) && dl_cm.login_anonymous(&err)) {
            steamcore::DepotDownloader dl(dl_cm);
            ok = dl.download_workshop_item(appid, pubid, wdir, &err, depot_id);
        }
        dl_cm.disconnect();

        {
            std::lock_guard<std::mutex> lk(g_gs.mu);
            g_gs.ugc_downloading.erase(pubid);
        }
        if (!ok) {
            std::fprintf(stderr, "[libsteam_api-arm64][UGC] Workshop download %llu failed: %s\n",
                         static_cast<unsigned long long>(pubid), err.c_str());
        } else {
            if (steamcore::steam_debug_enabled()) std::fprintf(stderr, "[libsteam_api-arm64][UGC] Workshop download %llu completed OK\n",
                         static_cast<unsigned long long>(pubid));
        }
        DownloadItemResult_t res{};
        res.m_unAppID = appid;
        res.m_nPublishedFileId = pubid;
        res.m_eResult = ok ? 1 : 2;
        g_gs.push_callback(DownloadItemResult_t::k_iCallback, &res, sizeof(res));
    });
    return true;
}

// ==================== ISteamUtils / ISteamInventory / ISteamNetworking / FakeIP stubs ====================

STEAM_EXPORT uint32_t SteamAPI_ISteamUtils_GetServerRealTime(void*) {
    return static_cast<uint32_t>(std::time(nullptr));
}
STEAM_EXPORT uint32_t SteamAPI_ISteamUtils_GetAppID(void*) { return g_gs.appid; }
STEAM_EXPORT void SteamAPI_ISteamUtils_SetWarningMessageHook(void*, void*) {}
STEAM_EXPORT bool SteamAPI_ISteamUtils_GetAPICallResult(
    void*,
    uint64_t h,
    void* buf,
    int32_t cb,
    int32_t expected,
    bool* pbFailed) {
    return SteamAPI_ManualDispatch_GetAPICallResult(1, h, buf, cb, expected, pbFailed);
}

namespace {

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

bool read_le16_checked(const uint8_t* p, size_t len, size_t& pos, uint16_t& out) {
    if (pos + 2 > len) return false;
    out = static_cast<uint16_t>(p[pos]) | (static_cast<uint16_t>(p[pos + 1]) << 8);
    pos += 2;
    return true;
}

bool read_le32_checked(const uint8_t* p, size_t len, size_t& pos, uint32_t& out) {
    if (pos + 4 > len) return false;
    out = static_cast<uint32_t>(p[pos]) |
          (static_cast<uint32_t>(p[pos + 1]) << 8) |
          (static_cast<uint32_t>(p[pos + 2]) << 16) |
          (static_cast<uint32_t>(p[pos + 3]) << 24);
    pos += 4;
    return true;
}

bool read_le64_checked(const uint8_t* p, size_t len, size_t& pos, uint64_t& out) {
    if (pos + 8 > len) return false;
    out = 0;
    for (int i = 0; i < 8; ++i) out |= static_cast<uint64_t>(p[pos + i]) << (i * 8);
    pos += 8;
    return true;
}

bool read_cstr_checked(const uint8_t* p, size_t len, size_t& pos, std::string& out) {
    size_t start = pos;
    while (pos < len && p[pos] != 0) ++pos;
    if (pos >= len) return false;
    out.assign(reinterpret_cast<const char*>(p + start), pos - start);
    ++pos; // consume NUL
    return true;
}

// Parses Valve Binary KeyValues (KeyValues::ReadAsBinary from steamclient.so)
bool parse_binary_kv_list(
    const uint8_t* p,
    size_t len,
    size_t& pos,
    InventoryItemProps& out_props,
    int depth) {
    if (depth > 32) return false;
    while (true) {
        if (pos >= len) return false;
        uint8_t type = p[pos++];
        if (type == 8) { // TYPE_NUMTYPES (end of sibling list)
            return true;
        }
        if (type > 10) return false;

        std::string key;
        if (!read_cstr_checked(p, len, pos, key)) return false;
        std::string key_lc = to_lower_ascii(key);

        auto store = [&](const std::string& val) {
            if (!key_lc.empty()) {
                if (out_props.values.find(key_lc) == out_props.values.end()) {
                    out_props.key_order.push_back(key);
                }
                out_props.values[key_lc] = val;
            }
        };

        switch (type) {
            case 0: { // TYPE_NONE (nested subkey)
                if (!parse_binary_kv_list(p, len, pos, out_props, depth + 1)) return false;
                break;
            }
            case 1: { // TYPE_STRING
                std::string val;
                if (!read_cstr_checked(p, len, pos, val)) return false;
                store(val);
                break;
            }
            case 2: { // TYPE_INT
                uint32_t v = 0;
                if (!read_le32_checked(p, len, pos, v)) return false;
                store(std::to_string(static_cast<int32_t>(v)));
                break;
            }
            case 3: { // TYPE_FLOAT
                uint32_t bits = 0;
                if (!read_le32_checked(p, len, pos, bits)) return false;
                float fv = 0.0f;
                std::memcpy(&fv, &bits, 4);
                char fbuf[64]{};
                std::snprintf(fbuf, sizeof(fbuf), "%g", fv);
                store(fbuf);
                break;
            }
            case 4: { // TYPE_PTR
                uint32_t v = 0;
                if (!read_le32_checked(p, len, pos, v)) return false;
                store(std::to_string(v));
                break;
            }
            case 5: { // TYPE_WSTRING (int32 char count + UTF-16LE code units)
                uint32_t nchars_u = 0;
                if (!read_le32_checked(p, len, pos, nchars_u)) return false;
                int32_t nchars = static_cast<int32_t>(nchars_u);
                if (nchars < 0 || pos + static_cast<size_t>(nchars) * 2u > len) return false;
                std::string utf8;
                for (int32_t i = 0; i < nchars; ++i) {
                    uint16_t ch = static_cast<uint16_t>(p[pos]) | (static_cast<uint16_t>(p[pos + 1]) << 8);
                    pos += 2;
                    if (ch < 0x80) {
                        utf8.push_back(static_cast<char>(ch));
                    } else if (ch < 0x800) {
                        utf8.push_back(static_cast<char>(0xC0 | (ch >> 6)));
                        utf8.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
                    } else {
                        utf8.push_back(static_cast<char>(0xE0 | (ch >> 12)));
                        utf8.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
                        utf8.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
                    }
                }
                store(utf8);
                break;
            }
            case 6: { // TYPE_COLOR (4 bytes RGBA)
                if (pos + 4 > len) return false;
                char cbuf[64]{};
                std::snprintf(cbuf, sizeof(cbuf), "%u %u %u %u", p[pos], p[pos + 1], p[pos + 2], p[pos + 3]);
                pos += 4;
                store(cbuf);
                break;
            }
            case 7: { // TYPE_UINT64
                uint64_t v = 0;
                if (!read_le64_checked(p, len, pos, v)) return false;
                store(std::to_string(v));
                break;
            }
            case 9: { // TYPE_BINARY_BLOB (int32 len + raw bytes)
                uint32_t blen_u = 0;
                if (!read_le32_checked(p, len, pos, blen_u)) return false;
                int32_t blen = static_cast<int32_t>(blen_u);
                if (blen < 0 || pos + static_cast<size_t>(blen) > len) return false;
                pos += static_cast<size_t>(blen);
                break;
            }
            case 10: { // TYPE_INT64
                uint64_t v = 0;
                if (!read_le64_checked(p, len, pos, v)) return false;
                store(std::to_string(static_cast<int64_t>(v)));
                break;
            }
            default:
                return false;
        }
    }
}

// Parses & verifies Valve's CClientInventory::SerializeResult binary blob (format verified from steamclient.so)
InventoryResultData parse_serialized_inventory(const uint8_t* buf, size_t len, uint32_t expected_appid) {
    InventoryResultData out;
    out.eresult = 2; // k_EResultFail
    if (!buf || len < 44) { // 20 header + 4 kv_len + 20 HMAC
        std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult failed: buffer too small (%zu bytes)\n", len);
        return out;
    }

    if (buf[0] != 0x30) {
        std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult failed: unsupported version 0x%02x\n", buf[0]);
        return out;
    }

    size_t pos = 1;
    uint8_t universe = buf[pos++];
    uint32_t account_id = 0;
    uint32_t appid = 0;
    uint32_t timestamp = 0;
    uint32_t nonce = 0;
    uint16_t item_count = 0;
    if (!read_le32_checked(buf, len, pos, account_id) ||
        !read_le32_checked(buf, len, pos, appid) ||
        !read_le32_checked(buf, len, pos, timestamp) ||
        !read_le32_checked(buf, len, pos, nonce) ||
        !read_le16_checked(buf, len, pos, item_count)) {
        return out;
    }
    (void)nonce;

    if (expected_appid != 0 && appid != expected_appid) {
        std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult failed: appid mismatch (%u != %u)\n",
                     appid, expected_appid);
        return out;
    }

    size_t items_bytes = static_cast<size_t>(item_count) * sizeof(SteamItemDetails_t);
    if (pos + items_bytes + 4 + 20 > len) {
        std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult failed: truncated items (%u items, %zu bytes)\n",
                     item_count, len);
        return out;
    }
    size_t items_offset = pos;
    pos += items_bytes;

    uint32_t kv_len = 0;
    if (!read_le32_checked(buf, len, pos, kv_len)) return out;
    size_t kv_offset = pos;
    if (kv_offset + kv_len + 20 != len) {
        std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult failed: invalid length (kv=%u total=%zu)\n",
                     kv_len, len);
        return out;
    }

    size_t signed_len = kv_offset + kv_len;
    uint8_t expected_mac[20]{};
    unsigned int mac_len = 0;
    if (!HMAC(EVP_sha1(), "Steam", 5, buf, signed_len, expected_mac, &mac_len) ||
        mac_len != 20 ||
        CRYPTO_memcmp(expected_mac, buf + signed_len, 20) != 0) {
        std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult failed: HMAC-SHA1 signature mismatch\n");
        return out;
    }

    // Reconstruct 64-bit Individual SteamID (Universe << 56 | Type=1 << 52 | Instance=1 << 32 | AccountID)
    out.steamid = (static_cast<uint64_t>(universe) << 56) |
                  (1ULL << 52) |
                  (1ULL << 32) |
                  static_cast<uint64_t>(account_id);
    out.appid = appid;
    out.timestamp = timestamp;

    out.items.resize(item_count);
    if (items_bytes > 0) {
        std::memcpy(out.items.data(), buf + items_offset, items_bytes);
    }

    out.item_props.resize(item_count);
    size_t kv_pos = 0;
    for (uint16_t i = 0; i < item_count; ++i) {
        if (!parse_binary_kv_list(buf + kv_offset, kv_len, kv_pos, out.item_props[i], 0)) {
            std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult failed: corrupt Binary KeyValues at item %u/%u\n",
                         i, item_count);
            out.items.clear();
            out.item_props.clear();
            return out;
        }
    }

    // Expiration check matching steamclient.so (3600s = 0xe10)
    uint32_t now = static_cast<uint32_t>(std::time(nullptr));
    if (now > timestamp && (now - timestamp) > 3600u) {
        std::fprintf(stderr, "[libsteam_api-arm64][Inventory] DeserializeResult expired (age=%us)\n", now - timestamp);
        out.eresult = 27; // k_EResultExpired
        return out;
    }

    out.eresult = 1; // k_EResultOK
    return out;
}

} // namespace

STEAM_EXPORT bool SteamAPI_ISteamInventory_DeserializeResult(
    void*,
    int32_t* pOut,
    const void* pBuffer,
    uint32_t unBufferSize,
    bool) {
    int32_t h = g_gs.next_inv_handle.fetch_add(1);
    InventoryResultData parsed = parse_serialized_inventory(
        static_cast<const uint8_t*>(pBuffer),
        unBufferSize,
        g_gs.appid);

    std::fprintf(
        stderr,
        "[libsteam_api-arm64][Inventory] DeserializeResult h=%d eresult=%d steamid=%llu items=%zu buf=%u\n",
        h,
        parsed.eresult,
        static_cast<unsigned long long>(parsed.steamid),
        parsed.items.size(),
        unBufferSize);

    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        g_gs.inv_results[h] = std::move(parsed);
    }
    if (pOut) *pOut = h;

    int32_t eres = 2;
    {
        std::lock_guard<std::mutex> lk(g_gs.mu);
        eres = g_gs.inv_results[h].eresult;
    }
    SteamInventoryResultReady_t cb{};
    cb.m_handle = h;
    cb.m_result = eres;
    g_gs.push_callback(SteamInventoryResultReady_t::k_iCallback, &cb, sizeof(cb));
    return true;
}

STEAM_EXPORT int32_t SteamAPI_ISteamInventory_GetResultStatus(void*, int32_t handle) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.inv_results.find(handle);
    if (it == g_gs.inv_results.end()) return 8; // k_EResultInvalidParam
    return it->second.eresult;
}

STEAM_EXPORT uint32_t SteamAPI_ISteamInventory_GetResultTimestamp(void*, int32_t handle) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.inv_results.find(handle);
    if (it == g_gs.inv_results.end()) return 0;
    return it->second.timestamp;
}

STEAM_EXPORT bool SteamAPI_ISteamInventory_CheckResultSteamID(void*, int32_t handle, uint64_t steamIDExpected) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.inv_results.find(handle);
    if (it == g_gs.inv_results.end() || it->second.eresult != 1) return false;
    return it->second.steamid == steamIDExpected;
}

STEAM_EXPORT bool SteamAPI_ISteamInventory_GetResultItems(
    void*,
    int32_t handle,
    void* pOutItemsArray,
    uint32_t* pCount) {
    if (!pCount) return false;
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.inv_results.find(handle);
    if (it == g_gs.inv_results.end() || (it->second.eresult != 1 && it->second.eresult != 27)) {
        *pCount = 0;
        return false;
    }
    uint32_t count = static_cast<uint32_t>(it->second.items.size());
    if (!pOutItemsArray) {
        *pCount = count;
        return true;
    }
    if (*pCount < count) {
        *pCount = count;
        return false;
    }
    if (count > 0) {
        std::memcpy(pOutItemsArray, it->second.items.data(), count * sizeof(SteamItemDetails_t));
    }
    *pCount = count;
    return true;
}

STEAM_EXPORT bool SteamAPI_ISteamInventory_GetResultItemProperty(
    void*,
    int32_t handle,
    uint32_t unItemIndex,
    const char* pchPropertyName,
    char* pchValueBuffer,
    uint32_t* punValueBufferSizeOut) {
    if (!punValueBufferSizeOut) return false;
    std::lock_guard<std::mutex> lk(g_gs.mu);
    auto it = g_gs.inv_results.find(handle);
    if (it == g_gs.inv_results.end() ||
        (it->second.eresult != 1 && it->second.eresult != 27) ||
        unItemIndex >= it->second.item_props.size()) {
        *punValueBufferSizeOut = 0;
        return false;
    }

    const auto& props = it->second.item_props[unItemIndex];
    const auto& detail = it->second.items[unItemIndex];
    std::string val;

    if (!pchPropertyName || *pchPropertyName == '\0') {
        // Return comma-separated list of available property names
        for (size_t i = 0; i < props.key_order.size(); ++i) {
            if (i > 0) val.push_back(',');
            val += props.key_order[i];
        }
    } else {
        std::string key_lc = to_lower_ascii(pchPropertyName);
        auto pit = props.values.find(key_lc);
        if (pit != props.values.end()) {
            val = pit->second;
        } else if (key_lc == "itemid") {
            val = std::to_string(detail.m_itemId);
        } else if (key_lc == "itemdefid") {
            val = std::to_string(detail.m_iDefinition);
        } else if (key_lc == "quantity") {
            val = std::to_string(detail.m_unQuantity);
        } else if (key_lc == "flags") {
            val = std::to_string(detail.m_unFlags);
        } else {
            *punValueBufferSizeOut = 0;
            return false;
        }
    }

    uint32_t needed = static_cast<uint32_t>(val.size() + 1);
    if (!pchValueBuffer) {
        *punValueBufferSizeOut = needed;
        return true;
    }
    if (*punValueBufferSizeOut < needed) {
        *punValueBufferSizeOut = needed;
        return false;
    }
    std::memcpy(pchValueBuffer, val.c_str(), needed);
    *punValueBufferSizeOut = needed;
    return true;
}

STEAM_EXPORT void SteamAPI_ISteamInventory_DestroyResult(void*, int32_t handle) {
    std::lock_guard<std::mutex> lk(g_gs.mu);
    g_gs.inv_results.erase(handle);
}

STEAM_EXPORT bool SteamAPI_ISteamNetworking_SendP2PPacket(void*, uint64_t, const void*, uint32_t, int32_t, int32_t) { return false; }
STEAM_EXPORT bool SteamAPI_ISteamNetworking_ReadP2PPacket(void*, void*, uint32_t, uint32_t* pMsgSize, uint64_t*, int32_t) {
    if (pMsgSize) *pMsgSize = 0;
    return false;
}
STEAM_EXPORT bool SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser(void*, uint64_t) { return false; }
STEAM_EXPORT bool SteamAPI_ISteamNetworking_CloseP2PSessionWithUser(void*, uint64_t) { return false; }
STEAM_EXPORT bool SteamAPI_ISteamNetworking_GetP2PSessionState(void*, uint64_t, void* pState) {
    if (pState) std::memset(pState, 0, 20);
    return false;
}

// FakeIP stubs (standalone GameNetworkingSockets uses direct IP CreateListenSocketIP)
STEAM_EXPORT bool SteamAPI_ISteamNetworkingSockets_BeginAsyncRequestFakeIP(void*, int32_t) { return false; }
STEAM_EXPORT void SteamAPI_ISteamNetworkingSockets_GetFakeIP(void*, int32_t, void* pOutRaw) {
    if (pOutRaw) {
        auto* pOut = static_cast<FakeIPResult_t*>(pOutRaw);
        std::memset(pOut, 0, sizeof(*pOut));
        pOut->m_eResult = 2; // k_EResultFail
    }
}
STEAM_EXPORT uint32_t SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2PFakeIP(void*, int32_t, int32_t, const void*) {
    return 0;
}
