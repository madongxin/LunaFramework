#include "AccountCharacters.h"
#include "GatewayAuthPolicy.h"
#include "game.pb.h"
#include <cassert>
#include <iostream>

int main() {
    using namespace characters;
    assert(ValidName("星月"));
    assert(ValidName("A1勇士"));
    assert(ValidName("123456789012"));
    for (const std::string &bad : {"", "甲", "a b", "a_", "1234567890123", "勇士🌙", "a/b"})
        assert(!ValidName(bad));
    std::vector<Character> roster;
    for (unsigned i = 1; i <= kSlots; ++i) {
        assert(FreeSlot(roster) == i);
        roster.push_back({i, i, "example", 0, 1, 0});
    }
    assert(FreeSlot(roster) == 0);
    roster.erase(roster.begin() + 2);
    assert(FreeSlot(roster) == 3);
    game::GameRequest req;
    auto check = [&] {
        const auto payload = req.SerializeAsString();
        assert(gameproto::IsPreAuthWhitelistPayload(payload));
        assert(gameproto::IsGatewayOwnedAuthPayload(payload));
    };
    req.mutable_account_login(); check();
    req.mutable_create_character(); check();
    req.mutable_delete_character(); check();
    req.mutable_list_characters(); check();
    std::cout << "account_characters_test PASS" << std::endl;
}
