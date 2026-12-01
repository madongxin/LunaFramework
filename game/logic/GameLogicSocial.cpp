/**
 * @file GameLogicSocial.cpp
 * @brief 聊天、好友列表、玩家简况与在线状态。
 * 从 GameLogic.cpp 原样搬迁，不改函数体。
 */
/**
 * @file GameLogic.cpp
 * @brief 玩法业务分发与内存态实现（Handle/Bind/AOI/资产同步）
 */

#include "GameLogic.h"

#include "AoiEvidence.h"
#include "AoiHoldGate.h"
#include "AoiPublishQueue.h"
#include "CommandSpec.h"
#include "FormalMode.h"
#include "ForwardMetaContext.h"
#include "FriendService.h"
#include "LogicMetrics.h"
#include "PacketTiming.h"
#include "MapCatalog.h"
#include "MapInstanceRegistry.h"
#include "MapPlacement.h"
#include "MapRuntime.h"
#include "MoveSendConfig.h"
#include "PublicError.h"
#include "SceneKind.h"

#include "MapLineView.h"
#include "PlacementAuthority.h"
#include "PlacementStore.h"
#include "PushReplayStore.h"
#include "SessionStore.h"
#include "AoiRecipientGate.h"
#include "BrpcGameDbRepository.h"
#include "GameLogicPush.h"
#include "GameLogicServiceImpl.h"
#include "GatewayPushClient.h"
#include "OpsMetrics.h"
#include "RpcOffloadPool.h"
#include "SessionRpcClient.h"
#include "session.pb.h"
#include "ConnectionPool.h"
#include "GameDbAssetStore.h"
#include "MailService.h"
#include "PlayerAccountStore.h"
#include "PlayerItemPersistQueue.h"
#include "PlayerItemStore.h"
#include "PlayerProfileStore.h"

#include "Logging.h"
#include "SocialText.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <memory>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <unordered_set>
#include <utility>
#include <vector>
#include "GameLogicEnvConfig.h"
#include "SessionTimingConfig.h"

#include "GameLogicInternal.h"

bool GameLogic::HandleChatSend(const game::ChatSendReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_chat_send();
    auto fail = [&](const char *code, const char *msg) {
        body->set_ok(false);
        body->set_error_code(code);
        body->set_message(msg);
        rsp->set_ok(false);
        rsp->set_error_code(code);
        rsp->set_message(msg);
        return false;
    };
    if (req.player_id() == 0)
        return fail("ERR_INVALID_ARGUMENT", "player_id required");
    if (!social::ValidWorldChannel(req.channel()))
        return fail("ERR_CHANNEL_FORBIDDEN", "channel not allowed");
    const bool whisper = social::IsWhisperChannel(req.channel());
    if (whisper && req.target_player_id() == 0)
        return fail("ERR_INVALID_ARGUMENT", "whisper requires target_player_id");
    if (whisper && req.target_player_id() == req.player_id())
        return fail("ERR_INVALID_ARGUMENT", "cannot whisper self");
    bool hide_whisper = false;
    if (whisper) {
        std::string gate_err;
        const FriendWhisperGate gate = FriendService::Instance().GateWhisper(
            req.player_id(), req.target_player_id(), &gate_err);
        if (gate == FriendWhisperGate::Reject) {
            const std::string code =
                gate_err.empty() ? std::string("ERR_ALREADY_BLOCKED") : gate_err;
            const bool unavailable = code == "ERR_DEPENDENCY_UNAVAILABLE";
            fail(code.c_str(), unavailable ? "whisper check unavailable" : "blocked");
            if (unavailable)
                rsp->set_retryable(true);
            return false;
        }
        hide_whisper = gate == FriendWhisperGate::Hide;
    }
    const size_t max_cp = static_cast<size_t>(ChatMaxCodepoints());
    const size_t max_bytes = static_cast<size_t>(ChatMaxBytes());
    std::string tec;
    if (!social::ValidWorldChatText(req.text(), max_cp, max_bytes, &tec))
        return fail(tec.empty() ? "ERR_TEXT_LENGTH" : tec.c_str(), "invalid chat text");
    ISessionStore &sessions_8 = SessionStore::Instance();
    if (!sessions_8.Available())
        return fail("ERR_DEPENDENCY_UNAVAILABLE", "chat requires redis");
    const int limit = ChatPerPlayer();
    const int win = ChatWindowSec();
    ISessionStore &sessions_7 = SessionStore::Instance();
    if (!sessions_7.ConsumeChatQuota(req.player_id(), limit, win))
        return fail("ERR_RATE_LIMITED", "chat rate limited");
    ISessionStore &sessions_6 = SessionStore::Instance();
    const uint64_t mid = sessions_6.NextWorldChatMessageId();
    if (mid == 0)
        return fail("ERR_DEPENDENCY_UNAVAILABLE", "chat seq unavailable");
    std::string sender_name;
    game::PlayerAttributes attrs;
    if (GetPlayerAttributes(req.player_id(), &attrs) && !attrs.player_name().empty())
        sender_name = attrs.player_name();
    if (sender_name.empty()) {
        std::string err;
        if (LoadProfileUnlocked(req.player_id(), &attrs, &err) && !attrs.player_name().empty())
            sender_name = attrs.player_name();
    }
    if (sender_name.empty())
        sender_name = "player";
    const std::string channel =
        req.channel().empty() ? (whisper ? "whisper" : "world") : req.channel();
    const int64_t now = NowMs();
    game::GameResponse inner;
    inner.set_ok(true);
    inner.set_seq(0);
    auto *n = inner.mutable_chat_notify();
    n->set_message_id(mid);
    n->set_sender_player_id(req.player_id());
    n->set_sender_name(sender_name);
    n->set_channel(channel);
    n->set_text(req.text());
    n->set_server_time_ms(now);
    if (whisper)
        n->set_target_player_id(req.target_player_id());
    std::string payload;
    if (inner.SerializeToString(&payload)) {
        std::vector<SessionStore::OnlinePushTarget> targets;
        if (whisper) {
            if (!hide_whisper) {
                SessionStore::OnlinePushTarget one;
                ISessionStore &sessions_5 = SessionStore::Instance();
                if (sessions_5.GetOnlinePushTarget(req.target_player_id(), &one))
                    targets.push_back(std::move(one));
            }
        } else {
            ISessionStore &sessions_4 = SessionStore::Instance();
            sessions_4.ListOnlinePushTargets(&targets, 256);
        }
        std::map<std::string, gwpush::PushBatchRequest> batches;
        for (const auto &t : targets) {
            if (t.gateway_id.empty() || t.session_id.empty())
                continue;
            auto &preq = batches[t.gateway_id];
            preq.set_gateway_instance_id(t.gateway_id);
            auto *m = preq.add_messages();
            m->set_player_id(t.player_id);
            m->set_session_id(t.session_id);
            m->set_server_seq(0);
            m->set_message_type(whisper ? "chat.whisper.v1" : "chat.world.v1");
            m->set_payload(payload);
            m->set_reliable(false);
            m->set_coalescable(false);
            m->set_fence_token(t.fence_token);
            m->set_generation(t.generation);
        }
        if (batches.empty() && !hide_whisper)
            LOG_WARN << "[chat] no online push targets sender=" << req.player_id();
        for (auto &kv : batches) {
            if (kv.second.messages_size() == 0)
                continue;
            gwpush::PushBatchResponse prsp;
            if (!GatewayPushClient::Instance().PushBatch(kv.first, kv.second, &prsp) ||
                !prsp.ok()) {
                LOG_WARN << "[chat] PushBatch failed gw=" << kv.first
                         << " n=" << kv.second.messages_size()
                         << " msg=" << (prsp.message().empty() ? "rpc" : prsp.message());
            }
        }
    }
    body->set_ok(true);
    body->set_error_code("OK");
    body->set_message("ok");
    body->set_message_id(mid);
    body->set_server_time_ms(now);
    body->set_channel(channel);
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

bool GameLogic::HandleFriendList(const game::FriendListReq &req, game::GameResponse *rsp) {
    return FriendService::Instance().HandleList(req, rsp);
}

static bool FillPublicBrief(uint64_t player_id, const std::string &exact_name,
                            game::PlayerBrief *out, std::string *err_code, std::string *err) {
    if (!out)
        return false;
    if (BrpcGameDbRepository::Instance().started()) {
        return BrpcGameDbRepository::Instance().LoadPlayerBrief(player_id, exact_name, out,
                                                                err_code, err);
    }
    PlayerProfileRow row;
    std::string code, msg;
    if (player_id != 0) {
        if (!PlayerProfileStore::Instance().Load(player_id, &row, &msg)) {
            if (err_code)
                *err_code = "ERR_DEPENDENCY_UNAVAILABLE";
            if (err)
                *err = msg;
            return false;
        }
        if (!row.exists) {
            if (err_code)
                *err_code = "ERR_PROFILE_NOT_FOUND";
            if (err)
                *err = "not found";
            return false;
        }
    } else {
        if (!PlayerProfileStore::Instance().LoadByExactName(exact_name, &row, &msg, &code)) {
            if (err_code)
                *err_code = code.empty() ? "ERR_DEPENDENCY_UNAVAILABLE" : code;
            if (err)
                *err = msg;
            return false;
        }
        if (!row.exists) {
            if (err_code)
                *err_code = "ERR_NOT_FOUND";
            if (err)
                *err = "not found";
            return false;
        }
    }
    out->set_player_id(row.player_id);
    out->set_player_name(row.player_name);
    out->set_max_hp(row.max_hp);
    out->set_max_mp(row.max_mp);
    return true;
}

bool GameLogic::HandleGetPlayerBrief(const game::GetPlayerBriefReq &req, game::GameResponse *rsp) {
    auto *body = rsp->mutable_get_player_brief();
    auto fail = [&](const char *code, const char *msg) {
        body->set_ok(false);
        body->set_error_code(code);
        body->set_message(msg);
        rsp->set_ok(false);
        rsp->set_error_code(code);
        rsp->set_message(msg);
        return false;
    };
    const uint64_t querier = req.player_id();
    if (querier == 0)
        return fail("ERR_UNAUTHENTICATED", "querier required");
    uint64_t target_id = req.target_player_id();
    std::string name;
    if (target_id == 0 && !req.player_name().empty()) {
        std::string nec;
        if (!social::NormalizePlayerName(req.player_name(), &name, &nec))
            return fail(nec.empty() ? "ERR_TEXT_LENGTH" : nec.c_str(), "invalid player_name");
        const int limit = NameQueryPerPlayer();
        const int win = NameQueryWindowSec();
        ISessionStore &sessions_3 = SessionStore::Instance();
            ISessionStore &sessions_2 = SessionStore::Instance();
        if (!sessions_3.Available() ||
            !sessions_2.ConsumeNameQueryQuota(querier, limit, win))
            return fail("ERR_RATE_LIMITED", "name query rate limited");
    } else if (target_id == 0) {
        return fail("ERR_INVALID_ARGUMENT", "target_player_id or player_name required");
    }
    game::PlayerBrief brief;
    std::string code, msg;
    if (!FillPublicBrief(target_id, name, &brief, &code, &msg))
        return fail(code.empty() ? "ERR_NOT_FOUND" : code.c_str(),
                    msg.empty() ? "not found" : msg.c_str());
    body->set_ok(true);
    body->set_error_code("OK");
    body->set_message("ok");
    *body->mutable_brief() = brief;
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}

bool GameLogic::HandleQueryOnlineState(const game::QueryOnlineStateReq &req,
                                       game::GameResponse *rsp) {
    auto *body = rsp->mutable_query_online_state();
    auto fail = [&](const char *code, const char *msg) {
        body->set_ok(false);
        body->set_error_code(code);
        body->set_message(msg);
        rsp->set_ok(false);
        rsp->set_error_code(code);
        rsp->set_message(msg);
        return false;
    };
    if (req.player_id() == 0)
        return fail("ERR_UNAUTHENTICATED", "querier required");
    const uint64_t target = req.target_player_id() != 0 ? req.target_player_id() : req.player_id();
    std::string state = "offline";
    SessionStore::PublicPresence pres;
    ISessionStore &sessions_1 = SessionStore::Instance();
    if (!sessions_1.QueryPublicPresence(target, &pres))
        return fail("ERR_DEPENDENCY_UNAVAILABLE", "session unavailable");
    state = pres.state;
    body->set_map_instance_id(pres.map_instance_id);
    body->set_gamelogic_instance_id(pres.gamelogic_instance_id);
    IPlacementStore &placement_2 = PlacementStore::Instance();
    if (pres.map_instance_id != 0 && placement_2.Available()) {
        PlacementRecord rec;
        IPlacementStore &placement_1 = PlacementStore::Instance();
        if (placement_1.Get(pres.map_instance_id, &rec)) {
            body->set_line_no(rec.line_no);
            body->set_map_template_id(rec.map_template_id);
            body->set_kind(rec.kind);
            if (body->gamelogic_instance_id().empty())
                body->set_gamelogic_instance_id(rec.owner_logic_server_id);
        }
    }
    body->set_ok(true);
    body->set_error_code("OK");
    body->set_message("ok");
    body->set_player_id(target);
    body->set_state(state);
    rsp->set_ok(true);
    rsp->set_message("ok");
    return true;
}
