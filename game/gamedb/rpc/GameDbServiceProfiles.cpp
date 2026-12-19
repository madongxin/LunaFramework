/** 档案协议转换、角色资料及最近安全位置。 */
#include "GameDbServiceImpl.h"

#include "LastSafePositionStore.h"
#include "SafeWriteMetrics.h"
#include "PlayerAccountStore.h"
#include "PlayerProfileStore.h"

#include <brpc/controller.h>

namespace {

void RowToGdb(const PlayerProfileRow &row, gdb::PlayerProfile *out) {
    if (!out)
        return;
    out->set_player_id(row.player_id);
    out->set_player_name(row.player_name);
    out->set_hp(row.hp);
    out->set_max_hp(row.max_hp);
    out->set_mp(row.mp);
    out->set_max_mp(row.max_mp);
    out->set_attack(row.attack);
    out->set_spell_power(row.spell_power);
    out->set_defense(row.defense);
    out->set_magic_resistance(row.magic_resistance);
    out->set_crit_chance(row.crit_chance);
    out->set_crit_damage(row.crit_damage);
    out->set_move_speed(row.move_speed);
    out->set_attack_speed(row.attack_speed);
    out->set_stats_version(row.stats_version);
    out->set_hero_id(row.hero_id);
    out->set_profession_id(row.profession_id != 0 ? row.profession_id : 1u);
    out->set_gender(row.gender);
}

PlayerProfileRow GdbToRow(const gdb::PlayerProfile &in) {
    PlayerProfileRow row;
    row.player_id = in.player_id();
    row.player_name = in.player_name();
    row.hp = in.hp();
    row.max_hp = in.max_hp();
    row.mp = in.mp();
    row.max_mp = in.max_mp();
    row.attack = in.attack();
    row.spell_power = in.spell_power();
    row.defense = in.defense();
    row.magic_resistance = in.magic_resistance();
    row.crit_chance = in.crit_chance();
    row.crit_damage = in.crit_damage();
    row.move_speed = in.move_speed();
    row.attack_speed = in.attack_speed();
    row.stats_version = in.stats_version();
    row.hero_id = in.hero_id();
    row.profession_id = in.profession_id() != 0 ? in.profession_id() : (in.hero_id() == 2 ? 2u : 1u);
    row.gender = in.gender();
    row.exists = true;
    return row;
}

}  // namespace

void GameDbServiceImpl::LoadPlayerProfile(::google::protobuf::RpcController *controller,
                                          const ::gdb::LoadPlayerProfileReq *request,
                                          ::gdb::LoadPlayerProfileRsp *response,
                                          ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("player_id required");
        return;
    }
    PlayerProfileStore::Instance().EnsureTable();
    PlayerProfileRow row;
    std::string err;
    if (!PlayerProfileStore::Instance().Load(request->player_id(), &row, &err)) {
        response->set_ok(false);
        response->set_error_code("DB_UNAVAILABLE");
        response->set_message(err);
        return;
    }
    if (!row.exists && request->ensure_default()) {
        AccountAuthRow acc;
        std::string name = "player";
        if (PlayerAccountStore::Instance().LoadAuth(request->player_id(), &acc) && acc.exists &&
            !acc.display_name.empty())
            name = acc.display_name;
        if (!acc.exists) {
            response->set_ok(false);
            response->set_exists(false);
            response->set_error_code("ACCOUNT_NOT_FOUND");
            response->set_message("account not found");
            return;
        }
        if (!PlayerProfileStore::Instance().EnsureDefault(request->player_id(), name, &err)) {
            response->set_ok(false);
            response->set_error_code("PROFILE_ENSURE_FAILED");
            response->set_message(err);
            return;
        }
        if (!PlayerProfileStore::Instance().Load(request->player_id(), &row, &err) || !row.exists) {
            response->set_ok(false);
            response->set_error_code("PROFILE_ENSURE_FAILED");
            response->set_message(err.empty() ? "profile missing after ensure" : err);
            return;
        }
    }
    response->set_ok(true);
    response->set_exists(row.exists);
    response->set_message(row.exists ? "ok" : "not found");
    if (!row.exists)
        response->set_error_code("ERR_PROFILE_NOT_FOUND");
    else
        RowToGdb(row, response->mutable_profile());
}

void GameDbServiceImpl::SavePlayerProfile(::google::protobuf::RpcController *controller,
                                          const ::gdb::SavePlayerProfileReq *request,
                                          ::gdb::SavePlayerProfileRsp *response,
                                          ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || !request->has_profile() || request->profile().player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("profile.player_id required");
        return;
    }
    PlayerProfileRow row = GdbToRow(request->profile());
    uint64_t ver = 0;
    std::string err, code;
    if (!PlayerProfileStore::Instance().Save(row, request->expected_stats_version(), &ver, &err,
                                             &code)) {
        response->set_ok(false);
        response->set_error_code(code.empty() ? "SAVE_FAILED" : code);
        response->set_message(err);
        return;
    }
    response->set_ok(true);
    response->set_message("ok");
    response->set_stats_version(ver);
}

void GameDbServiceImpl::LoadLastSafePosition(::google::protobuf::RpcController *controller,
                                             const ::gdb::LoadLastSafePositionReq *request,
                                             ::gdb::LoadLastSafePositionRsp *response,
                                             ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("player_id required");
        return;
    }
    LastSafePositionStore::Instance().EnsureTable();
    LastSafePositionRow row;
    std::string err;
    if (!LastSafePositionStore::Instance().Load(request->player_id(), &row, &err)) {
        response->set_ok(false);
        response->set_error_code("DB_UNAVAILABLE");
        response->set_message(err);
        return;
    }
    response->set_ok(true);
    response->set_exists(row.exists);
    response->set_message(row.exists ? "ok" : "not found");
    if (row.exists) {
        auto *p = response->mutable_pos();
        p->set_player_id(row.player_id);
        p->set_realm_id(row.realm_id);
        p->set_map_template_id(row.map_template_id);
        p->set_x(row.x);
        p->set_y(row.y);
        p->set_z(row.z);
        p->set_yaw(row.yaw);
        p->set_position_version(row.position_version);
    }
}

void GameDbServiceImpl::SaveLastSafePosition(::google::protobuf::RpcController *controller,
                                             const ::gdb::SaveLastSafePositionReq *request,
                                             ::gdb::SaveLastSafePositionRsp *response,
                                             ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || !request->has_pos() || request->pos().player_id() == 0) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("pos.player_id required");
        return;
    }
    LastSafePositionRow row;
    row.player_id = request->pos().player_id();
    row.realm_id = request->pos().realm_id() != 0 ? request->pos().realm_id() : 1;
    row.map_template_id = request->pos().map_template_id();
    row.x = request->pos().x();
    row.y = request->pos().y();
    row.z = request->pos().z();
    row.yaw = request->pos().yaw();
    uint64_t ver = 0;
    bool skipped = false;
    std::string err, code;
    bool attempted = false;
    const bool saved = LastSafePositionStore::Instance().Save(
        row, request->expected_position_version(), &ver, &skipped, &err, &code, &attempted);
    if (attempted) {
        auto &counter = saved ? safe_write::sql_ok : safe_write::sql_failed;
        counter.fetch_add(1, std::memory_order_relaxed);
    }
    if (!saved) {
        response->set_ok(false);
        response->set_skipped(skipped);
        response->set_error_code(code.empty() ? "SAVE_FAILED" : code);
        response->set_message(err);
        return;
    }
    response->set_ok(true);
    response->set_message("ok");
    response->set_position_version(ver);
    response->set_skipped(false);
}

void GameDbServiceImpl::LoadPlayerBrief(::google::protobuf::RpcController *controller,
                                        const ::gdb::LoadPlayerBriefReq *request,
                                        ::gdb::LoadPlayerBriefRsp *response,
                                        ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || (request->player_id() == 0 && request->player_name().empty())) {
        response->set_ok(false);
        response->set_error_code("ERR_INVALID_ARGUMENT");
        response->set_message("player_id or player_name required");
        return;
    }
    PlayerProfileStore::Instance().EnsureTable();
    PlayerProfileRow row;
    std::string err, code;
    if (request->player_id() != 0) {
        if (!PlayerProfileStore::Instance().Load(request->player_id(), &row, &err)) {
            response->set_ok(false);
            response->set_error_code("ERR_DEPENDENCY_UNAVAILABLE");
            response->set_message(err);
            return;
        }
        if (!row.exists) {
            response->set_ok(true);
            response->set_exists(false);
            response->set_error_code("ERR_PROFILE_NOT_FOUND");
            response->set_message("not found");
            return;
        }
    } else {
        if (!PlayerProfileStore::Instance().LoadByExactName(request->player_name(), &row, &err,
                                                            &code)) {
            response->set_ok(false);
            response->set_ambiguous(code == "ERR_NAME_AMBIGUOUS");
            response->set_error_code(code.empty() ? "ERR_DEPENDENCY_UNAVAILABLE" : code);
            response->set_message(err);
            return;
        }
        if (!row.exists) {
            response->set_ok(true);
            response->set_exists(false);
            response->set_error_code("ERR_NOT_FOUND");
            response->set_message("not found");
            return;
        }
    }
    response->set_ok(true);
    response->set_exists(true);
    response->set_message("ok");
    response->set_player_id(row.player_id);
    response->set_player_name(row.player_name);
    response->set_max_hp(row.max_hp);
    response->set_max_mp(row.max_mp);
}
