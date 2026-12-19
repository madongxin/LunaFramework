#include "ConfigLineTrim.h"
#include <utility>
/**
 * @file AuthServiceImpl.cpp
 * @brief AuthServiceImpl 实现：Login/VerifyToken 与限流、口令卸载
 */
#include "AuthServiceImpl.h"

#include "AuthTokenStore.h"
#include "RedisPool.h"
#include "SecureRandom.h"
#include "SessionStore.h"
#include "AuthLoginRateLimit.h"
#include "BrpcNamingUtil.h"
#include "FormalMode.h"
#include "LunaServerPaths.h"
#include "Logging.h"
#include "PasswordExec.h"
#include "PasswordHash.h"
#include "PlayerAccountStore.h"

#include <brpc/channel.h>
#include <brpc/controller.h>

#include "gamedb.pb.h"

#include <atomic>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

std::string Trim(std::string s) { return ConfigLineTrim(std::move(s)); }

std::string ReadCnfValue(const std::string &path, const char *key) {
    std::ifstream in(path);
    if (!in || !key)
        return {};
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        if (Trim(line.substr(0, eq)) == key)
            return Trim(line.substr(eq + 1));
    }
    return {};
}

std::vector<std::string> SplitAddrs(const std::string &gamedb) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < gamedb.size()) {
        const auto comma = gamedb.find(',', i);
        const auto part =
            Trim(gamedb.substr(i, comma == std::string::npos ? std::string::npos : comma - i));
        if (!part.empty())
            out.push_back(part);
        if (comma == std::string::npos)
            break;
        i = comma + 1;
    }
    return out;
}

std::string ReadGamedbList() {
    std::string session_cnf = "../config/session.cnf";
    std::string resolved;
    if (LunaServerPaths::ResolveProjectSubdir("config/session.cnf", &resolved))
        session_cnf = resolved;
    std::string gamedb = ReadCnfValue(session_cnf, "gamedb_addrs");
    if (gamedb.empty()) {
        std::string gw = "../config/gateway.cnf";
        if (LunaServerPaths::ResolveProjectSubdir("config/gateway.cnf", &resolved))
            gw = resolved;
        gamedb = ReadCnfValue(gw, "gamedb_addrs");
    }
    return gamedb;
}

brpc::Channel *CachedGameDbChannel() {
    static std::mutex mu;
    static std::unique_ptr<brpc::Channel> ch;
    static std::string cached_naming;
    const auto addrs = SplitAddrs(ReadGamedbList());
    std::lock_guard<std::mutex> lk(mu);
    // 配置路径暂时解析失败时保留已经连上的 channel，避免健康检查把 GameDB 判死。
    if (addrs.empty())
        return ch.get();
    const std::string naming = BuildListNamingUrl(addrs);
    const std::string lb = SessionLoadBalancerName(addrs.size());
    if (ch && cached_naming == naming)
        return ch.get();
    auto neu = std::make_unique<brpc::Channel>();
    brpc::ChannelOptions opt;
    opt.timeout_ms = 2000;
    opt.max_retry = 0;
    const int rc =
        lb.empty() ? neu->Init(naming.c_str(), &opt) : neu->Init(naming.c_str(), lb.c_str(), &opt);
    if (rc != 0) {
        LOG_WARN << "AuthService GameDB channel init failed naming=" << naming;
        return ch.get();
    }
    ch = std::move(neu);
    cached_naming = naming;
    LOG_INFO << "AuthService GameDB channel ready " << naming
             << " lb=" << (lb.empty() ? "none" : lb);
    return ch.get();
}

struct AuthLookup {
    bool ok = false;
    bool exists = false;
    bool banned = false;
    uint64_t account_id = 0;
    std::string password_hash;
    std::string password_salt;
    int password_iters = 0;
    bool has_password = false;
    bool device_matches = false;
    std::string err;
};

bool LookupViaGameDb(uint64_t player_id, const std::string &device_id, AuthLookup *out) {
    *out = AuthLookup{};
    brpc::Channel *ch = CachedGameDbChannel();
    if (!ch) {
        out->err = "gamedb channel unavailable";
        return false;
    }
    gdb::GameDbService_Stub stub(ch);
    gdb::LookupAccountReq req;
    req.set_player_id(player_id);
    req.set_device_id(device_id);
    gdb::LookupAccountRsp rsp;
    brpc::Controller cntl;
    stub.LookupAccount(&cntl, &req, &rsp, nullptr);
    if (cntl.Failed() || !rsp.ok()) {
        out->err = cntl.Failed() ? cntl.ErrorText() : rsp.message();
        return false;
    }
    out->ok = true;
    out->exists = rsp.exists();
    out->banned = rsp.banned();
    out->account_id = rsp.account_id() ? rsp.account_id() : player_id;
    out->password_hash = rsp.password_hash();
    out->password_salt = rsp.password_salt();
    out->password_iters = rsp.password_iters();
    out->has_password = rsp.has_password();
    out->device_matches = rsp.device_matches();
    return true;
}

bool LookupLocal(uint64_t player_id, AuthLookup *out) {
    *out = AuthLookup{};
    if (!PlayerAccountStore::Instance().Available())
        PlayerAccountStore::Instance().EnsureTable();
    AccountAuthRow row;
    if (!PlayerAccountStore::Instance().LoadAuth(player_id, &row)) {
        out->err = "local account load failed";
        return false;
    }
    out->ok = true;
    out->exists = row.exists;
    out->banned = row.banned;
    out->account_id = row.account_id ? row.account_id : player_id;
    out->password_hash = row.password_hash;
    out->password_salt = row.password_salt;
    out->password_iters = row.password_iters;
    out->has_password = row.has_password;
    return true;
}

bool LookupAccount(uint64_t player_id, const std::string &device_id, AuthLookup *out) {
    if (LookupViaGameDb(player_id, device_id, out))
        return true;
    if (FormalModeEnabled()) {
        out->err = out->err.empty() ? "formal mode: gamedb required" : out->err;
        return false;
    }
    LOG_WARN << "AuthService GameDB lookup failed; DEV fallback to local PlayerAccountStore"
             << " err=" << out->err;
    return LookupLocal(player_id, out);
}

/** 登录失败限流：Redis 共享状态（多 Auth 实例）；不可用时进程内降级 */
bool LoginRateLimited(uint64_t player_id) {
    return AuthLoginRateLimit::Instance().IsLimited(player_id);
}

void RecordLoginFail(uint64_t player_id) { AuthLoginRateLimit::Instance().RecordFail(player_id); }

void ClearLoginFail(uint64_t player_id) { AuthLoginRateLimit::Instance().Clear(player_id); }

// 票据与在线 access / refresh token 使用独立命名空间，只存摘要。
std::string TicketKey(const std::string &ticket) {
    std::string digest;
    if (ticket.empty() || ticket.size() > 128 || !PasswordHash::Sha256Hex(ticket, &digest))
        return {};
    return SessionStore::Instance().key_prefix() + "account:ticket:" + digest;
}

bool IssueTicket(uint64_t account, std::string *ticket) {
    if (!SessionStore::Instance().Available() || !SecureRandom::Hex(32, ticket))
        return false;
    const auto key = TicketKey(*ticket);
    auto lease = RedisPool::Instance().Acquire();
    std::vector<std::string> reply;
    return !key.empty() && lease && lease->Eval(
        "if redis.call('SET',KEYS[1],ARGV[1],'NX','EX',600) then return {'1'} end return {'0'}",
        {key}, {std::to_string(account)}, &reply) && reply.size() == 1 && reply[0] == "1";
}

uint64_t TicketOwner(const std::string &ticket, bool consume) {
    if (!SessionStore::Instance().Available())
        return 0;
    const auto key = TicketKey(ticket);
    auto lease = RedisPool::Instance().Acquire();
    std::vector<std::string> reply;
    if (key.empty() || !lease || !lease->Eval(
            "local id=redis.call('GET',KEYS[1]); if not id then return {} end "
            "if ARGV[1]=='1' then redis.call('DEL',KEYS[1]) end return {id}",
            {key}, {consume ? "1" : "0"}, &reply) || reply.size() != 1)
        return 0;
    return std::strtoull(reply[0].c_str(), nullptr, 10);
}

using DbMethod = void (gdb::GameDbService_Stub::*)(google::protobuf::RpcController *,
    const gdb::CharacterCommand *, game::CharacterRoster *, google::protobuf::Closure *);

bool RunCharacter(DbMethod method, const gdb::CharacterCommand &cmd, game::CharacterRoster *rsp) {
    rsp->Clear();
    auto *ch = CachedGameDbChannel();
    if (ch) {
        brpc::Controller cntl;
        gdb::GameDbService_Stub stub(ch);
        (stub.*method)(&cntl, &cmd, rsp, nullptr);
        if (!cntl.Failed())
            return rsp->ok();
    }
    rsp->Clear();
    rsp->set_error_code("GAMEDB_UNAVAILABLE");
    return false;
}

bool Authorized(uint64_t owner, uint64_t player, bool legacy, auth::LoginResponse *rsp) {
    gdb::CharacterCommand cmd;
    cmd.set_account_id(owner);
    cmd.set_player_id(player);
    if (legacy)
        cmd.set_idempotency_key("legacy");
    game::CharacterRoster result;
    if (RunCharacter(&gdb::GameDbService_Stub::AuthorizeCharacter, cmd, &result) &&
        result.affected_player_id() == player && result.account_id() == owner)
        return true;
    rsp->set_error_code(result.error_code().empty() ? "ERR_CHARACTER_NOT_FOUND" : result.error_code());
    rsp->set_message("character unavailable");
    return false;
}

template <class Req>
bool RosterOwner(const Req &req, gdb::CharacterCommand *cmd, game::CharacterRoster *rsp) {
    rsp->Clear();
    if (!req.account_id() || TicketOwner(req.account_ticket(), false) != req.account_id()) {
        rsp->set_error_code("ERR_ACCOUNT_TICKET");
        return false;
    }
    cmd->set_account_id(req.account_id());
    return true;
}

// 密码校验仍由 PasswordExec 卸载。
void FinishLoginOk(uint64_t player_id, uint64_t account_id, ::auth::LoginResponse *response) {
    std::string access;
    std::string refresh;
    if (AuthTokenStore::Instance().Available()) {
        if (!AuthTokenStore::Instance().IssueTokenPair(player_id, account_id, 3600, 86400 * 7,
                                                       &access, &refresh)) {
            LOG_WARN << "AuthTokenStore IssueTokenPair failed; continue without tokens";
        }
    }
    ClearLoginFail(player_id);
    response->set_ok(true);
    response->set_message("auth ok");
    response->set_account_id(account_id);
    response->set_player_id(player_id);
    response->set_banned(false);
    if (!access.empty()) {
        response->set_access_token(access);
        response->set_refresh_token(refresh);
    }
    static std::atomic<uint32_t> login_logs{0};
    if ((login_logs.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
        LOG_INFO << "AuthService Login ok player_id=" << player_id
                 << " access=" << PasswordHash::RedactSecret(access)
                 << " refresh=" << PasswordHash::RedactSecret(refresh);
    }
}

}  // namespace

bool AuthGameDbReachable(int timeout_ms) {
    brpc::Channel *ch = CachedGameDbChannel();
    if (!ch)
        return false;
    gdb::LoadPlayerReq req;
    gdb::LoadPlayerRsp rsp;
    brpc::Controller cntl;
    cntl.set_timeout_ms(timeout_ms > 0 ? timeout_ms : 800);
    req.set_player_id(0);
    gdb::GameDbService_Stub stub(ch);
    stub.LoadPlayer(&cntl, &req, &rsp, nullptr);
    return !cntl.Failed();
}

void AuthServiceImpl::Login(::google::protobuf::RpcController *controller,
                            const ::auth::LoginRequest *request, ::auth::LoginResponse *response,
                            ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->player_id() == 0 || request->device_id().empty()) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("player_id and device_id required");
        return;
    }
    if (LoginRateLimited(request->player_id())) {
        response->set_ok(false);
        response->set_error_code("RATE_LIMITED");
        response->set_message("too many login failures");
        return;
    }

    if (!AuthTokenStore::Instance().Available())
        AuthTokenStore::Instance().InitFromConfig();

    if (!request->account_ticket().empty()) {
        const auto owner = request->credential().empty() ? TicketOwner(request->account_ticket(), true) : 0;
        if (!owner) {
            response->set_error_code("ERR_ACCOUNT_TICKET");
            response->set_message("invalid or expired account ticket");
            return;
        }
        if (Authorized(owner, request->player_id(), false, response))
            FinishLoginOk(request->player_id(), owner, response);
        return;
    }
    AuthLookup lu;
    if (!LookupAccount(request->player_id(), request->device_id(), &lu)) {
        response->set_ok(false);
        response->set_error_code("ACCOUNT_LOOKUP_FAILED");
        response->set_message(lu.err.empty() ? "account lookup failed" : lu.err);
        return;
    }
    if (!lu.exists || lu.account_id != request->player_id()) {
        response->set_ok(false);
        response->set_error_code("ACCOUNT_NOT_FOUND");
        response->set_message("account not registered");
        RecordLoginFail(request->player_id());
        return;
    }
    if (lu.banned) {
        response->set_ok(false);
        response->set_error_code("BANNED");
        response->set_message("account banned");
        response->set_banned(true);
        return;
    }

    // 有密码的账号必须校验；无密码旧账号仅在非正式模式允许空凭证。
    // 校验放到独立线程，归还 brpc 工作线程，进图和改路由不再排在密码哈希后面。
    if (lu.has_password) {
        if (request->credential().empty()) {
            response->set_ok(false);
            response->set_error_code("BAD_CREDENTIAL");
            response->set_message("invalid credential");
            RecordLoginFail(request->player_id());
            LOG_INFO << "AuthService Login fail player_id=" << request->player_id()
                     << " reason=bad_credential";
            return;
        }
        const uint64_t player_id = request->player_id();
        const uint64_t account_id = lu.account_id;
        const std::string credential = request->credential();
        const std::string salt = lu.password_salt;
        const std::string hash = lu.password_hash;
        const int iters = lu.password_iters;
        done_guard.release();
        auto *rsp = response;
        auto finish = [player_id, account_id, credential, salt, hash, iters, rsp, done]() {
            if (!PasswordHash::VerifyPassword(credential, salt, iters, hash)) {
                rsp->set_ok(false);
                rsp->set_error_code("BAD_CREDENTIAL");
                rsp->set_message("invalid credential");
                RecordLoginFail(player_id);
                LOG_INFO << "AuthService Login fail player_id=" << player_id
                         << " reason=bad_credential";
            } else if (Authorized(account_id, player_id, true, rsp)) {
                FinishLoginOk(player_id, account_id, rsp);
            }
            if (done)
                done->Run();
        };
        if (!PasswordExec::Instance().Post(finish))
            finish();
        return;
    }
    if (FormalModeEnabled()) {
        response->set_ok(false);
        response->set_error_code("PASSWORD_REQUIRED");
        response->set_message("account has no password; re-register in formal mode");
        return;
    }
    if (Authorized(lu.account_id, request->player_id(), true, response))
        FinishLoginOk(request->player_id(), lu.account_id, response);
}

void AuthServiceImpl::Register(::google::protobuf::RpcController *controller,
                               const ::auth::RegisterRequest *request,
                               ::auth::RegisterResponse *response,
                               ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!request || request->device_id().empty() || request->password().size() < 6) {
        response->set_ok(false);
        response->set_error_code("INVALID_ARG");
        response->set_message("device_id and password(>=6) required");
        return;
    }

    const std::string device_id = request->device_id();
    const std::string display_name = request->display_name();
    const std::string password = request->password();
    std::string idem = request->idempotency_key();
    done_guard.release();
    auto *rsp = response;
    auto finish = [device_id, display_name, password, idem, rsp, done]() mutable {
        std::string salt;
        std::string hash;
        if (!PasswordHash::GenerateSalt(&salt) ||
            !PasswordHash::HashPassword(password, salt, PasswordHash::kDefaultIterations, &hash)) {
            rsp->set_ok(false);
            rsp->set_error_code("HASH_FAILED");
            rsp->set_message("password hash failed");
            if (done)
                done->Run();
            return;
        }
        brpc::Channel *ch = CachedGameDbChannel();
        if (!ch) {
            if (FormalModeEnabled()) {
                rsp->set_ok(false);
                rsp->set_error_code("GAMEDB_REQUIRED");
                rsp->set_message("formal mode: register requires GameDB");
                if (done)
                    done->Run();
                return;
            }
            uint64_t pid = 0;
            std::string err;
            if (!PlayerAccountStore::Instance().RegisterWithPassword(
                    device_id, display_name, hash, salt, PasswordHash::kDefaultIterations, &pid,
                    &err)) {
                rsp->set_ok(false);
                rsp->set_error_code("REGISTER_FAILED");
                rsp->set_message(err);
                if (done)
                    done->Run();
                return;
            }
            rsp->set_ok(true);
            rsp->set_message("ok");
            rsp->set_player_id(pid);
            rsp->set_account_id(pid);
            LOG_WARN << "AuthService Register DEV local MySQL player_id=" << pid;
            if (done)
                done->Run();
            return;
        }
        gdb::GameDbService_Stub stub(ch);
        gdb::RegisterAccountReq req;
        req.set_device_id(device_id);
        req.set_display_name(display_name);
        req.set_password_hash(hash);
        req.set_password_salt(salt);
        req.set_password_iters(PasswordHash::kDefaultIterations);
        if (idem.empty()) {
            std::string fp;
            if (PasswordHash::Sha256Hex(device_id + "|" + password, &fp))
                idem = "reg:" + device_id + ":" + fp.substr(0, 16);
            else
                idem = "reg:" + device_id;
        }
        req.set_idempotency_key(idem);
        gdb::RegisterAccountRsp grsp;
        brpc::Controller cntl;
        cntl.set_timeout_ms(2000);
        stub.RegisterAccount(&cntl, &req, &grsp, nullptr);
        if (cntl.Failed() || !grsp.ok()) {
            rsp->set_ok(false);
            rsp->set_error_code(grsp.error_code().empty() ? "REGISTER_FAILED" : grsp.error_code());
            rsp->set_message(cntl.Failed() ? cntl.ErrorText() : grsp.message());
            if (done)
                done->Run();
            return;
        }
        rsp->set_ok(true);
        rsp->set_message("ok");
        rsp->set_player_id(grsp.player_id());
        rsp->set_account_id(grsp.account_id());
        LOG_INFO << "AuthService Register ok player_id=" << grsp.player_id()
                 << " device=" << device_id;
        if (done)
            done->Run();
    };
    if (!PasswordExec::Instance().Post(finish))
        finish();
}

void AuthServiceImpl::VerifyToken(::google::protobuf::RpcController *controller,
                                  const ::auth::VerifyTokenRequest *request,
                                  ::auth::VerifyTokenResponse *response,
                                  ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!AuthTokenStore::Instance().Available())
        AuthTokenStore::Instance().InitFromConfig();
    std::string err;
    const bool ok = AuthTokenStore::Instance().VerifyAccessToken(request->player_id(),
                                                                 request->access_token(), &err);
    response->set_ok(ok);
    response->set_message(ok ? "ok" : err);
    if (ok) {
        response->set_account_id(request->player_id());
        response->set_player_id(request->player_id());
    }
}

void AuthServiceImpl::RefreshToken(::google::protobuf::RpcController *controller,
                                   const ::auth::RefreshTokenRequest *request,
                                   ::auth::RefreshTokenResponse *response,
                                   ::google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    response->Clear();
    if (!AuthTokenStore::Instance().Available())
        AuthTokenStore::Instance().InitFromConfig();
    std::string err;
    std::string neu_access;
    std::string neu_refresh;
    if (!AuthTokenStore::Instance().RefreshAccessToken(request->player_id(),
                                                       request->refresh_token(), 3600, &neu_access,
                                                       &err, &neu_refresh)) {
        response->set_ok(false);
        response->set_message(err.empty() ? "refresh failed" : err);
        return;
    }
    response->set_ok(true);
    response->set_access_token(neu_access);
    response->set_refresh_token(neu_refresh);
}

void AuthServiceImpl::AccountLogin(google::protobuf::RpcController *,
        const game::AccountLoginReq *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    rsp->Clear();
    const auto id = req->account_id();
    if (!id || req->credential().empty() || req->credential().size() > 256 || LoginRateLimited(id)) {
        rsp->set_error_code("ERR_ACCOUNT_LOGIN");
        return;
    }
    AuthLookup row;
    if (!LookupViaGameDb(id, req->device_id(), &row)) {
        rsp->set_error_code("GAMEDB_UNAVAILABLE");
        return;
    }
    if (!row.exists || row.account_id != id || row.banned || !row.has_password ||
        (req->credential() == "luna123" && !row.device_matches)) {
        RecordLoginFail(id);
        rsp->set_error_code("ERR_ACCOUNT_LOGIN");
        return;
    }
    guard.release();
    auto verify = [id, row, password = req->credential(), rsp, done]() {
        brpc::ClosureGuard completion(done);
        if (!PasswordHash::VerifyPassword(password,row.password_salt,row.password_iters,row.password_hash)) {
            RecordLoginFail(id);
            rsp->set_error_code("ERR_ACCOUNT_LOGIN");
            return;
        }
        ClearLoginFail(id);
        gdb::CharacterCommand cmd;
        cmd.set_account_id(id);
        if (!RunCharacter(&gdb::GameDbService_Stub::ListAccountCharacters,cmd,rsp))
            return;
        std::string ticket;
        if (!IssueTicket(id,&ticket)) {
            rsp->Clear();
            rsp->set_error_code("ERR_ACCOUNT_TICKET");
            return;
        }
        rsp->set_account_ticket(ticket);
    };
    if (!PasswordExec::Instance().Post(verify))
        verify();
}

void AuthServiceImpl::ListCharacters(google::protobuf::RpcController *,
        const game::ListCharactersReq *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    gdb::CharacterCommand cmd;
    if (RosterOwner(*req,&cmd,rsp))
        RunCharacter(&gdb::GameDbService_Stub::ListAccountCharacters,cmd,rsp);
}

void AuthServiceImpl::CreateCharacter(google::protobuf::RpcController *,
        const game::CreateCharacterReq *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    gdb::CharacterCommand cmd;
    if (!RosterOwner(*req,&cmd,rsp))
        return;
    cmd.set_name(req->name());
    cmd.set_hero_id(req->hero_id());
    cmd.set_idempotency_key(req->idempotency_key());
    RunCharacter(&gdb::GameDbService_Stub::CreateAccountCharacter,cmd,rsp);
}

void AuthServiceImpl::DeleteCharacter(google::protobuf::RpcController *,
        const game::DeleteCharacterReq *req, game::CharacterRoster *rsp, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    gdb::CharacterCommand cmd;
    if (!RosterOwner(*req,&cmd,rsp) ||
        !RunCharacter(&gdb::GameDbService_Stub::ListAccountCharacters,cmd,rsp))
        return;
    bool matched = false;
    for (const auto &ch : rsp->characters())
        if (ch.player_id() == req->character_id() && ch.name() == req->confirm_name())
            matched = true;
    rsp->Clear();
    if (!matched) {
        rsp->set_error_code("ERR_CONFIRM_NAME");
        return;
    }
    // 先验归属再设短期删除栅栏。保留宽限期会话，Redis 不可用时拒绝。
    // 已认证但尚未 Acquire 的请求也受同一栅栏保护。超时后不主动解锁，避免误判提交失败。
    const auto key = SessionStore::Instance().key_prefix() + "session:" + std::to_string(req->character_id());
    {
        auto lease = RedisPool::Instance().Acquire();
        std::vector<std::string> reply;
        if (!lease || !lease->Eval(
            "if redis.call('EXISTS',KEYS[1])==1 then return {'online'} end "
            "if redis.call('SET',KEYS[2],1,'NX','EX',600) then return {'ok'} end return {'busy'}",
            {key,key + ":deleting"}, {}, &reply) || reply.size() != 1 || reply[0] != "ok") {
            rsp->set_error_code(!reply.empty() && reply[0] == "online" ?
                "ERR_CHARACTER_ONLINE" : "ERR_CHARACTER_BUSY");
            return;
        }
    }
    cmd.set_player_id(req->character_id());
    cmd.set_name(req->confirm_name());
    RunCharacter(&gdb::GameDbService_Stub::SoftDeleteAccountCharacter,cmd,rsp);
}
