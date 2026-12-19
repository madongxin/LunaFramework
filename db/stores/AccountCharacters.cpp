#include "AccountCharacters.h"
#include "Connection.h"
#include "ConnectionPool.h"
#include "PlayerProfileStore.h"
#include <cstdlib>

namespace characters {
bool ValidName(const std::string &s) {
    // 只收 ASCII 字母数字和 U+4E00..U+9FFF，按码点计数而非字节数。
    unsigned count = 0;
    for (size_t i = 0; i < s.size();) {
        if (++count > 12)
            return false;
        const unsigned char a = s[i++];
        if ((a >= '0' && a <= '9') || (a >= 'a' && a <= 'z') || (a >= 'A' && a <= 'Z'))
            continue;
        if (a < 0xe4 || a > 0xe9 || i + 2 > s.size())
            return false;
        const unsigned char b = s[i++], c = s[i++];
        if ((b & 192) != 128 || (c & 192) != 128)
            return false;
        const unsigned cp = ((a & 15) << 12) | ((b & 63) << 6) | (c & 63);
        if (cp < 0x4e00 || cp > 0x9fff)
            return false;
    }
    return count >= 2;
}

unsigned FreeSlot(const std::vector<Character> &roster) {
    bool used[kSlots + 1]{};
    for (const auto &ch : roster) {
        if (ch.slot == 0 || ch.slot > kSlots || used[ch.slot])
            return 0;
        used[ch.slot] = true;
    }
    for (unsigned i = 1; i <= kSlots; ++i)
        if (!used[i])
            return i;
    return 0;
}

namespace {
using Rows = std::vector<std::vector<std::string>>;
using std::to_string;
uint64_t Id(const std::string &s) { return std::strtoull(s.c_str(), nullptr, 10); }
bool Read(Connection &c, const std::string &account, Result &out) {
    Rows rows;
    if (!c.QueryPrepared("SELECT player_id,slot_no,char_name,hero_id,profession_id,"
                         "IFNULL(UNIX_TIMESTAMP(last_login_at),0) FROM account_character "
                         "WHERE account_id=? AND deleted_at IS NULL ORDER BY slot_no", {account}, &rows))
        return false;
    out.roster.clear();
    for (const auto &r : rows) {
        if (r.size() != 6)
            return false;
        out.roster.push_back({Id(r[0]), unsigned(Id(r[1])), r[2], unsigned(Id(r[3])),
                              unsigned(Id(r[4])), int64_t(Id(r[5]))});
    }
    return out.roster.size() <= kSlots;
}

const char *Create(Connection &c, const Command &cmd, Result &out) {
    if (!ValidName(cmd.name) || cmd.hero > 2 || cmd.key.empty() || cmd.key.size() > 64)
        return "ERR_INVALID_CHARACTER";
    const auto account = to_string(cmd.account);
    Rows rows;
    // 先查幂等记录再检查容量。删除后重放原请求不得复活旧角色或再占槽。
    if (!c.QueryPrepared("SELECT player_id,char_name,hero_id,deleted_at IS NULL FROM "
                         "account_character WHERE account_id=? AND create_key=?", {account,cmd.key}, &rows))
        return "DB_ERROR";
    if (!rows.empty()) {
        const auto &r = rows.front();
        if (r[1] != cmd.name || Id(r[2]) != cmd.hero || r[3] != "1")
            return "ERR_CREATE_KEY_CONFLICT";
        out.affected = Id(r[0]);
        return nullptr;
    }
    const auto slot = FreeSlot(out.roster);
    if (!slot)
        return "ERR_CHARACTER_LIMIT";
    if (!c.UpdatePrepared("INSERT INTO player_account(owner_account_id,display_name,idempotency_key) "
                          "VALUES(?,?,CONCAT('character:',UUID()))", {account,cmd.name}))
        return "DB_ERROR";
    if (!c.QueryPrepared("SELECT LAST_INSERT_ID()", {}, &rows) || rows.empty())
        return "DB_ERROR";
    out.affected = Id(rows.front()[0]);
    if (!out.affected)
        return "DB_ERROR";
    const auto player = to_string(out.affected);
    const auto hero = to_string(cmd.hero);
    const std::string profession = cmd.hero == 2 ? "2" : "1";
    if (!c.UpdatePrepared("INSERT INTO account_character(player_id,account_id,slot_no,char_name,"
                          "hero_id,profession_id,create_key) VALUES(?,?,?,?,?,?,?)",
                          {player,account,to_string(slot),cmd.name,hero,profession,cmd.key})) {
        if (c.QueryPrepared("SELECT 1 FROM account_character WHERE active_name=? FOR UPDATE",
                            {cmd.name}, &rows) && !rows.empty())
            return "ERR_CHARACTER_NAME_TAKEN";
        return "DB_ERROR";
    }
    std::string err;
    if (!PlayerProfileStore::Instance().InsertDefaultOnConnection(&c,out.affected,cmd.name,&err) ||
        !c.UpdatePrepared("UPDATE player_profile SET hero_id=?,profession_id=?,gender=? WHERE player_id=?",
                          {hero,profession,cmd.hero == 0 ? "0" : "1",player}))
        return "DB_ERROR";
    return nullptr;
}

const char *Mutate(Connection &c, const Command &cmd, Result &out) {
    const auto account = to_string(cmd.account), player = to_string(cmd.player);
    Rows rows;
    // 两台 GameDB 共用账号根行锁，串行决定空槽、归属和删除状态。
    if (!c.QueryPrepared("SELECT banned FROM player_account WHERE player_id=? AND owner_account_id=0 "
                         "FOR UPDATE", {account}, &rows))
        return "DB_ERROR";
    if (rows.empty() || rows[0][0] != "0")
        return "ERR_ACCOUNT_UNAVAILABLE";
    if (!Read(c,account,out))
        return "DB_ERROR";
    if (cmd.op == Operation::List)
        return nullptr;
    if (cmd.op == Operation::Create)
        return Create(c,cmd,out);

    if (!c.QueryPrepared("SELECT c.char_name,a.banned FROM account_character c JOIN player_account a "
                         "ON a.player_id=c.player_id WHERE c.account_id=? AND c.player_id=? "
                         "AND c.deleted_at IS NULL AND (a.owner_account_id=c.account_id OR "
                         "(a.owner_account_id=0 AND a.player_id=c.account_id)) FOR UPDATE",
                         {account,player}, &rows))
        return "DB_ERROR";
    if (rows.empty()) {
        // 旧客户端第一次密码登录：仅从未建角的根行可占用一号槽。
        if (cmd.op != Operation::Authorize || cmd.account != cmd.player || cmd.key != "legacy")
            return "ERR_CHARACTER_NOT_FOUND";
        if (!c.QueryPrepared("SELECT 1 FROM account_character WHERE account_id=? LIMIT 1", {account}, &rows))
            return "DB_ERROR";
        if (!rows.empty())
            return "ERR_CHARACTER_NOT_FOUND";
        if (!c.UpdatePrepared("INSERT INTO account_character(player_id,account_id,slot_no,char_name,"
                              "hero_id,profession_id) SELECT player_id,player_id,1,CONCAT('旅人',"
                              "CONV(player_id,10,36)),hero_id,profession_id FROM player_profile WHERE player_id=?",
                              {player}))
            return "DB_ERROR";
        // 预处理语句关闭后连接级 affected_rows 不可靠，直接核验本事务内的归属。
        if (!c.QueryPrepared("SELECT 1 FROM account_character WHERE player_id=? AND account_id=? "
                             "AND deleted_at IS NULL", {player,account}, &rows) || rows.size() != 1)
            return "DB_ERROR";
    } else if (rows[0][1] != "0") {
        return "BANNED";
    }
    if (cmd.op == Operation::Delete) {
        if (rows.empty() || rows[0][0] != cmd.name)
            return "ERR_CONFIRM_NAME";
        if (!c.UpdatePrepared("UPDATE account_character SET deleted_at=NOW() WHERE player_id=?", {player}))
            return "DB_ERROR";
    } else if (!c.UpdatePrepared("UPDATE account_character SET last_login_at=NOW() WHERE player_id=?",
                                 {player})) {
        return "DB_ERROR";
    }
    out.affected = cmd.player;
    return nullptr;
}
}  // namespace

Result Execute(const Command &cmd) {
    Result out;
    auto conn = ConnectionPool::getconnectionPool()->getConnection();
    if (!conn || !conn->begin())
        return {"DB_ERROR",0,{}};
    auto err = Mutate(*conn,cmd,out);
    if (!err && cmd.op != Operation::List && !Read(*conn,to_string(cmd.account),out))
        err = "DB_ERROR";
    if (err || !conn->commit()) {
        conn->rollback();
        return {err ? err : "UNKNOWN_RESULT",0,{}};
    }
    return out;
}
}  // namespace characters
