/**
 * @brief 领取回执的 JSON 编解码。解析成功和可验证是两个独立条件，旧回执仍允许读取。
 */

#include "MailStore.h"

#include <json/json.h>
#include <sstream>

std::string MailStore::FormatClaimAfterState(const std::string &claim_tx_id, int64_t row_version,
                                             uint64_t asset_version,
                                             const std::vector<MailReceiptGrant> &grants) const {
    Json::Value root;
    root["attachment"] = "CLAIMED";
    root["tx"] = claim_tx_id;
    root["row_version"] = static_cast<Json::Int64>(row_version);
    root["asset_version"] = static_cast<Json::UInt64>(asset_version);
    root["verifiable"] = true;
    Json::Value items(Json::arrayValue);
    for (const auto &g : grants) {
        Json::Value one;
        one["asset_id"] = static_cast<Json::UInt64>(g.asset_id);
        one["count"] = g.count;
        items.append(std::move(one));
    }
    root["grants"] = items;
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    return Json::writeString(builder, root);
}

bool MailStore::ParseClaimAfterState(const std::string &after, MailClaimReceiptData *out) const {
    if (!out)
        return false;
    *out = MailClaimReceiptData{};
    Json::CharReaderBuilder builder;
    std::string errs;
    std::istringstream in(after);
    Json::Value root;
    if (!Json::parseFromStream(builder, in, &root, &errs) || !root.isObject())
        return false;
    auto read_u64 = [](const Json::Value &v, uint64_t *dest) -> bool {
        if (!dest)
            return false;
        if (v.isUInt64()) {
            *dest = v.asUInt64();
            return true;
        }
        if (v.isInt64() && v.asInt64() > 0) {
            *dest = static_cast<uint64_t>(v.asInt64());
            return true;
        }
        return false;
    };
    if (root.isMember("tx") && root["tx"].isString())
        out->claim_tx_id = root["tx"].asString();
    uint64_t ver = 0;
    const bool has_ver =
        root.isMember("asset_version") && read_u64(root["asset_version"], &ver) && ver > 0;
    if (has_ver)
        out->asset_version_at_claim = ver;
    bool grants_ok = root.isMember("grants") && root["grants"].isArray();
    if (grants_ok) {
        for (const auto &g : root["grants"]) {
            uint64_t asset_id = 0;
            uint64_t count = 0;
            if (!g.isObject() || !read_u64(g["asset_id"], &asset_id) ||
                !read_u64(g["count"], &count) || count > 0xFFFFFFFFu) {
                grants_ok = false;
                out->grants.clear();
                break;
            }
            MailReceiptGrant item;
            item.asset_id = asset_id;
            item.count = static_cast<uint32_t>(count);
            out->grants.push_back(item);
        }
    }
    out->verifiable = grants_ok && !out->claim_tx_id.empty() && has_ver && !out->grants.empty();
    return true;
}
