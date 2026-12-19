#include "GameDbServiceImpl.h"
#include "AccountCharacters.h"
#include <brpc/controller.h>

namespace {
void HandleCharacter(characters::Operation op, const gdb::CharacterCommand *req,
                     game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    rsp->Clear();
    if (!req || !req->account_id()) {
        rsp->set_error_code("INVALID_ARG");
        return;
    }
    auto result = characters::Execute({op,req->account_id(),req->player_id(),req->name(),
                                       req->idempotency_key(),req->hero_id()});
    if (!result.error.empty()) {
        rsp->set_error_code(result.error);
        return;
    }
    rsp->set_account_id(req->account_id());
    rsp->set_max_slots(characters::kSlots);
    rsp->set_affected_player_id(result.affected);
    for (const auto &ch : result.roster) {
        auto *out = rsp->add_characters();
        out->set_player_id(ch.player);
        out->set_slot_no(ch.slot);
        out->set_name(ch.name);
        out->set_hero_id(ch.hero);
        out->set_profession_id(ch.profession);
        out->set_last_login_at(ch.last_login);
    }
    rsp->set_ok(true);
}
}  // namespace

void GameDbServiceImpl::ListAccountCharacters(google::protobuf::RpcController *,
        const gdb::CharacterCommand *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    HandleCharacter(characters::Operation::List, req, rsp, done);
}

void GameDbServiceImpl::CreateAccountCharacter(google::protobuf::RpcController *,
        const gdb::CharacterCommand *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    HandleCharacter(characters::Operation::Create, req, rsp, done);
}

void GameDbServiceImpl::SoftDeleteAccountCharacter(google::protobuf::RpcController *,
        const gdb::CharacterCommand *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    HandleCharacter(characters::Operation::Delete, req, rsp, done);
}

void GameDbServiceImpl::AuthorizeCharacter(google::protobuf::RpcController *,
        const gdb::CharacterCommand *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    HandleCharacter(characters::Operation::Authorize, req, rsp, done);
}
