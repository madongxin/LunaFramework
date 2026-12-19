#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace characters {
constexpr unsigned kSlots = 5;
enum class Operation { List, Create, Delete, Authorize };
struct Command {
    Operation op;
    uint64_t account, player;
    std::string name, key;
    unsigned hero;
};
struct Character {
    uint64_t player;
    unsigned slot;
    std::string name;
    unsigned hero, profession;
    int64_t last_login;
};
struct Result {
    std::string error;
    uint64_t affected = 0;
    std::vector<Character> roster;
};
bool ValidName(const std::string &name);
unsigned FreeSlot(const std::vector<Character> &roster);
Result Execute(const Command &cmd);
}  // namespace characters
