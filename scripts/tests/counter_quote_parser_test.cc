#include "counter_quote_parser.h"
#include <cassert>
#include <string>
int main() {
    const std::string valid = R"({"v":1,"name":"足金手镯","material":"足金","category":"手镯","weight":12345,"price":70000,"labor":10000,"discount":0,"total":874150})";
    CounterQuote q;
    assert(ParseCounterQuote(valid.c_str(), q));
    assert(q.weight_mg == 12345 && q.metal_fen == 864150 && q.total_fen == 874150);
    for (const auto& pair : {std::pair<std::string,std::string>{"874150","874151"}, {"12345","-1"}, {"12345","1.5"}, {"70000","10000001"}, {"\"v\":1","\"v\":2"}, {"\"discount\":0","\"discount\":9999999"}, {"足金手镯","\\u0000"}}) {
        std::string bad = valid; bad.replace(bad.find(pair.first), pair.first.size(), pair.second);
        assert(!ParseCounterQuote(bad.c_str(), q));
    }
    assert(!ParseCounterQuote((valid + " trailing").c_str(), q));
    assert(!ParseCounterQuote("{}", q));
    std::string invalid = valid; invalid.replace(invalid.find("足金手镯"), strlen("足金手镯"), "\xff");
    assert(!ParseCounterQuote(invalid.c_str(), q));
}
