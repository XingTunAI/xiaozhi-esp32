#pragma once
#include <cJSON.h>
#include <cmath>
#include <cstring>
#include "counter_quote.h"

inline bool ParseCounterQuote(const char* json, CounterQuote& q) {
    if (strstr(json, "\\u0000")) return false;
    const char* end = nullptr;
    cJSON* root = cJSON_ParseWithOpts(json, &end, true);
    if (!root)
        return false;
    auto number = [root](const char* key, uint64_t maximum, uint64_t& out) {
        const auto* item = cJSON_GetObjectItemCaseSensitive(root, key);
        if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) || item->valuedouble < 0 ||
            item->valuedouble > maximum || std::floor(item->valuedouble) != item->valuedouble)
            return false;
        out = static_cast<uint64_t>(item->valuedouble);
        return true;
    };
    auto text = [root](const char* key, char* out, size_t capacity) {
        const auto* item = cJSON_GetObjectItemCaseSensitive(root, key);
        if (!cJSON_IsString(item) || !item->valuestring)
            return false;
        size_t size = strlen(item->valuestring);
        if (!size || size >= capacity)
            return false;
        const auto* s = reinterpret_cast<const unsigned char*>(item->valuestring);
        for (size_t i = 0; i < size;) {
            unsigned c = s[i++];
            if (c < 32 || c == 127)
                return false;
            if (c < 128)
                continue;
            int count = c >= 0xc2 && c <= 0xdf   ? 1
                        : c >= 0xe0 && c <= 0xef ? 2
                        : c >= 0xf0 && c <= 0xf4 ? 3
                                                 : -1;
            if (count < 0 || i + count > size)
                return false;
            if ((c == 0xe0 && s[i] < 0xa0) || (c == 0xed && s[i] >= 0xa0) ||
                (c == 0xf0 && s[i] < 0x90) || (c == 0xf4 && s[i] >= 0x90))
                return false;
            while (count--)
                if ((s[i++] & 0xc0) != 0x80)
                    return false;
        }
        memcpy(out, item->valuestring, size + 1);
        return true;
    };
    uint64_t version = 0, weight = 0, price = 0;
    bool valid =
        cJSON_IsObject(root) && number("v", 1, version) && version == 1 &&
        text("name", q.name, sizeof(q.name)) && text("material", q.material, sizeof(q.material)) &&
        text("category", q.category, sizeof(q.category)) && number("weight", 10000000, weight) &&
        weight > 0 && number("price", 10000000, price) && price > 0 &&
        number("labor", 100000000000ULL, q.labor_fen) &&
        number("discount", 100000000000ULL, q.discount_fen) &&
        number("total", 200000000000ULL, q.total_fen);
    if (valid) {
        q.weight_mg = weight;
        q.price_fen = price;
        q.metal_fen = (weight * price + 500) / 1000;
        valid = q.discount_fen <= q.metal_fen + q.labor_fen &&
                q.total_fen == q.metal_fen + q.labor_fen - q.discount_fen;
    }
    cJSON_Delete(root);
    return valid;
}
