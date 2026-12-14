#include "ItemMutationKey.h"

#include <cstdio>

int main() {
    using item_mutation::GameDbKey;
    using item_mutation::LocalKey;

    if (!LocalKey("grant", 5, 7, 3, nullptr).empty() ||
        GameDbKey("grant", 5, 7, 3, 19, nullptr) != "logic:grant:5:7:3:v19" ||
        GameDbKey("consume", 5, 7, 3, 20, nullptr) != "logic:consume:5:7:3:v20")
        return 1;

    ForwardRouteMeta meta;
    meta.session_id = "s:1";
    if (!LocalKey("consume", 5, 7, 3, &meta).empty() ||
        GameDbKey("consume", 5, 7, 3, 19, &meta) != "logic:consume:s:1:0:consume:5:7:3")
        return 2;

    meta.client_seq = 42;
    if (LocalKey("grant", 5, 7, 3, &meta) != "s:1:42:grant:5:7:3" ||
        LocalKey("consume", 5, 7, 3, &meta) != "s:1:42:consume:5:7:3" ||
        GameDbKey("grant", 5, 7, 3, 19, &meta) != "logic:grant:s:1:42:grant:5:7:3")
        return 3;
    std::puts("item_mutation_key_test PASS");
    return 0;
}
