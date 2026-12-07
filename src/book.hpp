#pragma once
#include <nlohmann/json.hpp>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace depth {
using Json = nlohmann::json;
using Id = std::uint64_t;
using Units = std::int64_t;
using Levels = std::vector<std::pair<Units, Units>>;
using Side = std::map<Units, Units>;
constexpr std::size_t max_message = 1024 * 1024;
constexpr std::size_t max_pending = 256;
struct Diff {
    Id first, last, previous;
    Levels bids, asks;
};
class Book {
public:
    std::string accept(const Json& record);
    Json view(const std::string& result) const;
    Json levels() const;
    bool trusted() const { return live_; }
private:
    Side bids_, asks_;
    std::optional<Id> last_;
    std::deque<Diff> pending_;
    bool live_ = false;
    std::optional<Units> bid_floor_, ask_ceiling_;
    void reset();
    std::string consume(Diff d);
    std::string buffer(Diff d);
};
Json header(const std::string& source);
void check_header(const Json& r);
int replay(const char* path, std::optional<Id> drop, bool dump);
}
