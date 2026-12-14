/**
 * 领取回执的编码和解码不连数据库。走 IMailStore，对象仍是默认实例。
 */
#include "MailStore.h"

#include <cstdio>
#include <string>
#include <vector>

int main() {
    IMailStore &store = MailStore::Instance();
    std::vector<MailReceiptGrant> grants(1);
    grants[0].asset_id = 1001;
    grants[0].count = 3;
    const std::string encoded = store.FormatClaimAfterState("tx-mail-1", 7, 42, grants);
    MailClaimReceiptData parsed;
    if (!store.ParseClaimAfterState(encoded, &parsed) || !parsed.verifiable ||
        parsed.claim_tx_id != "tx-mail-1" || parsed.asset_version_at_claim != 42 ||
        parsed.grants.size() != 1 || parsed.grants[0].asset_id != 1001 ||
        parsed.grants[0].count != 3) {
        std::printf("FAIL receipt roundtrip\n");
        return 1;
    }
    MailClaimReceiptData bad;
    if (store.ParseClaimAfterState("not-json", &bad) || bad.verifiable) {
        std::printf("FAIL invalid receipt\n");
        return 1;
    }
    // 旧回执可以解析，但缺少版本和奖励明细时不能用于核对领取结果。
    if (!store.ParseClaimAfterState(R"({"tx":"legacy"})", &parsed) || parsed.verifiable ||
        parsed.claim_tx_id != "legacy" || !parsed.grants.empty())
        return 2;
    // 后续条目数量越界时，不能留下前面已解析的部分奖励。
    const std::string overflow =
        R"({"tx":"bad","asset_version":4,"grants":[{"asset_id":1,"count":1},)"
        R"({"asset_id":2,"count":4294967296}]})";
    if (!store.ParseClaimAfterState(overflow, &parsed) || parsed.verifiable || !parsed.grants.empty())
        return 3;
    std::printf("OK mail_store_receipt\n");
    return 0;
}
