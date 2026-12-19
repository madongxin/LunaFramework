// 仅在独立的临时 MySQL / Redis 和回环 GameDB 上运行，不能使用正式配置。
#include "AccountCharacters.h"
#include "AuthServiceImpl.h"
#include "GameDbServiceImpl.h"
#include "LunaServerPaths.h"
#include "PasswordHash.h"
#include "RedisPool.h"
#include "SessionStore.h"
#include <brpc/server.h>
#include <cassert>
#include <fstream>
#include <future>
#include <iostream>

namespace {
struct Done : google::protobuf::Closure {
    std::promise<void> done;
    void Run() override { done.set_value(); }
    void Wait() { done.get_future().get(); }
};

bool Isolated(const char *path, const std::string &first) {
    if (!path) return false;
    std::ifstream in(path);
    std::string line;
    return std::getline(in, line) && line == first;
}
}

int main() {
    std::string cnf;
    if (!LunaServerPaths::ResolveProjectSubdir("config/session.cnf",&cnf) ||
        !Isolated(cnf.c_str(),"gamedb_addrs=127.0.0.1:38581") ||
        !Isolated(std::getenv("LUNASERVER_TEST_MYSQL_CNF"),"port=33808") ||
        !Isolated(std::getenv("LUNASERVER_TEST_REDIS_CNF"),"port=36381"))
        return 2;
    GameDbServiceImpl db;
    brpc::Server server;
    assert(server.AddService(&db,brpc::SERVER_DOESNT_OWN_SERVICE) == 0);
    brpc::ServerOptions opts;
    opts.num_threads = 3;
    assert(server.Start("127.0.0.1:38581",&opts) == 0);
    assert(SessionStore::Instance().InitFromConfig());
    assert(SessionStore::Instance().key_prefix()=="mc:test:");
    AuthServiceImpl service;
    const std::string pw = "luna123";
    auth::RegisterRequest reg;
    reg.set_device_id("mc-test-original");
    reg.set_display_name("guest");
    reg.set_password(pw);
    auth::RegisterResponse registered;
    Done registered_done;
    service.Register(nullptr,&reg,&registered,&registered_done);
    registered_done.Wait();
    assert(registered.ok());
    auto owner = registered.player_id();

    auto sign = [&](std::string device) {
        game::AccountLoginReq request;
        request.set_account_id(owner);
        request.set_device_id(device);
        request.set_credential(pw);
        game::CharacterRoster roster;
        Done done;
        service.AccountLogin(nullptr,&request,&roster,&done);
        done.Wait();
        return roster;
    };
    assert(!sign("other-device").ok());
    auto login = sign(reg.device_id());
    assert(login.ok() && login.max_slots()==5 && login.characters_size()==0);
    auto create = [&](std::string name, unsigned hero, std::string key) {
        game::CreateCharacterReq req;
        req.set_account_id(owner);
        req.set_account_ticket(login.account_ticket());
        req.set_name(name);
        req.set_hero_id(hero);
        req.set_idempotency_key(key);
        game::CharacterRoster result;
        service.CreateCharacter(nullptr,&req,&result,nullptr);
        return result;
    };
    auto a = create("月光游侠",2,"first");
    assert(a.ok() && a.characters(0).profession_id()==2);
    auto id = a.affected_player_id();
    assert(create("月光游侠",2,"first").affected_player_id()==id);
    assert(!create("另一角色",1,"first").ok());
    assert(!create("月光游侠",1,"second").ok());
    assert(!create("非法职业",3,"bad").ok());
    assert(create("女勇者",1,"second").ok());
    assert(create("男勇者",0,"third").ok());
    assert(create("战士甲",0,"fourth").ok());
    auto pending = std::async(std::launch::async,create,"战士乙",0,"fifth");
    auto b = create("战士丙",1,"sixth");
    auto c = pending.get();
    assert(b.ok()!=c.ok());
    assert((b.ok()?b:c).characters_size()==5);
    assert(!create("超出上限",1,"seventh").ok());
    std::cout << "PASS create, idempotency, concurrent slot and name uniqueness" << std::endl;

    auto remove = [&](std::string name) {
        game::DeleteCharacterReq req;
        req.set_account_id(owner);
        req.set_account_ticket(login.account_ticket());
        req.set_character_id(id);
        req.set_confirm_name(name);
        game::CharacterRoster result;
        service.DeleteCharacter(nullptr,&req,&result,nullptr);
        return result;
    };
    assert(!remove("错误名字").ok());
    auto key = "mc:test:session:" + std::to_string(id);
    auto lease = RedisPool::Instance().Acquire();
    assert(lease);
    for (auto state : {"ONLINE","DISCONNECTED"}) {
        std::vector<std::string> replies;
        assert(lease->Eval("redis.call('HSET',KEYS[1],'state',ARGV[1]);return {'1'}",
                           {key},{state},&replies));
        assert(remove("月光游侠").error_code()=="ERR_CHARACTER_ONLINE");
    }
    assert(lease->Del(key));
    auto enter = [&](uint64_t player, std::string ticket) {
        auth::LoginRequest req;
        req.set_player_id(player);
        req.set_device_id(reg.device_id());
        req.set_account_ticket(ticket);
        if (ticket.empty()) req.set_credential(pw);
        auth::LoginResponse rsp;
        Done done;
        service.Login(nullptr,&req,&rsp,&done);
        done.Wait();
        return rsp;
    };
    auto ticket = sign(reg.device_id()).account_ticket();
    assert(!ticket.empty());
    assert(!enter(1,ticket).ok()); // 合成旧账号的角色不属于本账号
    ticket = sign(reg.device_id()).account_ticket();
    auto ok = enter(id,ticket);
    assert(ok.ok() && ok.account_id()==owner && ok.player_id()==id);
    assert(!enter(id,ticket).ok());
    assert(remove("月光游侠").ok());
    assert(!create("月光游侠",2,"first").ok());
    auto replacement = create("月光游侠",1,"replacement");
    assert(replacement.ok() && replacement.affected_player_id()!=id && replacement.characters(0).slot_no()==1);
    assert(!enter(id,sign(reg.device_id()).account_ticket()).ok());
    std::string digest;
    assert(PasswordHash::Sha256Hex(login.account_ticket(),&digest));
    std::vector<std::string> reply;
    assert(lease->Eval("return {redis.call('EXPIRE',KEYS[1],0)}",{"mc:test:account:ticket:"+digest},{},&reply));
    assert(create("票据过期",0,"expired").error_code()=="ERR_ACCOUNT_TICKET");
    lease = RedisLease{};
    reg.set_device_id("mc-test-legacy");
    Done legacy;
    service.Register(nullptr,&reg,&registered,&legacy);
    legacy.Wait();
    assert(registered.ok());
    auto old = enter(registered.player_id(),"");
    if (!old.ok()) std::cerr << "legacy login failed: " << old.error_code() << std::endl;
    assert(old.ok());
    std::cout << "PASS online/grace, delete, reuse, ownership, ticket replay/expiry, legacy" << std::endl;
    server.Stop(0);
    server.Join();
}
