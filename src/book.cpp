#include "book.hpp"
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace depth {
namespace {
constexpr Units scale = 100000000;
Units units(const std::string& s) {
    if (s.empty()) throw std::invalid_argument("empty decimal");
    const auto point = s.find('.');
    const auto whole = point == s.npos ? s.size() : point;
    const auto fraction = point == s.npos ? 0 : s.size() - point - 1;
    if (!whole || (point != s.npos && !fraction) || fraction > 8)
        throw std::invalid_argument("expected unsigned decimal with 0..8 fractional places");
    Units value = 0;
    auto append = [&](int digit) {
        if (value > (std::numeric_limits<Units>::max() - digit) / 10)
            throw std::out_of_range("fixed-point overflow");
        value = value * 10 + digit;
    };
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (i == point) continue;
        if (s[i] < '0' || s[i] > '9') throw std::invalid_argument("invalid decimal digit");
        append(s[i] - '0');
    }
    for (std::size_t i = fraction; i < 8; ++i) append(0);
    return value;
}
std::string decimal(Units value) {
    auto digits = std::to_string(scale + value % scale).substr(1);
    return std::to_string(value / scale) + "." + digits;
}
Id id(const Json& j) {
    if (!j.is_number_unsigned()) throw std::invalid_argument("expected unsigned sequence ID");
    return j.get<Id>();
}
Levels parse_levels(const Json& a) {
    if (!a.is_array()) throw std::invalid_argument("expected levels array");
    Levels out;
    for (const auto& row : a) {
        if (!row.is_array() || row.size() != 2) throw std::invalid_argument("invalid level");
        auto price = units(row.at(0).get<std::string>());
        if (!price) throw std::invalid_argument("zero price");
        out.emplace_back(price, units(row.at(1).get<std::string>()));
    }
    return out;
}
void update(Side& side, const Levels& levels) {
    for (auto [price, qty] : levels) {
        if (qty) side[price] = qty;
        else side.erase(price);
    }
}
Json level(const Side::value_type& v) { return {decimal(v.first), decimal(v.second)}; }
}

void Book::reset() {
    live_ = false;
    last_.reset();
    bids_.clear();
    asks_.clear();
    bid_floor_.reset();
    ask_ceiling_.reset();
    pending_.clear();
}
std::string Book::buffer(Diff d) {
    const bool overflow = pending_.size() == max_pending;
    if (overflow) reset();
    pending_.push_back(std::move(d));
    return overflow ? "overflow" : "buffered";
}
std::string Book::consume(Diff d) {
    if (!last_) return buffer(std::move(d));
    if (d.last < *last_ || (live_ && d.last == *last_)) return "stale";
    if (live_ ? d.previous != *last_ : d.first > *last_) {
        reset();
        buffer(std::move(d));
        return "gap";
    }
    update(bids_, d.bids);
    update(asks_, d.asks);
    // A truncated snapshot leaves deeper resting orders unknown.
    if ((bid_floor_ && (bids_.empty() || bids_.rbegin()->first < *bid_floor_)) ||
        (ask_ceiling_ && (asks_.empty() || asks_.begin()->first > *ask_ceiling_))) {
        reset();
        return "depth_exhausted";
    }
    const bool bridge = !live_;
    live_ = true;
    last_ = d.last;
    return bridge ? "bridged" : "applied";
}
std::string Book::accept(const Json& r) {
    const auto kind = r.at("kind").get<std::string>();
    if (kind == "reset") { reset(); return "reset"; }
    const auto& p = r.at("payload");
    if (kind == "diff") {
        if (p.at("s") != "BTCUSDT" || p.at("e") != "depthUpdate")
            throw std::invalid_argument("unexpected depth stream");
        Diff d{id(p.at("U")), id(p.at("u")), id(p.at("pu")),
               parse_levels(p.at("b")), parse_levels(p.at("a"))};
        if (d.first > d.last) throw std::invalid_argument("inverted event range");
        return consume(std::move(d));
    }
    if (kind != "snapshot") throw std::invalid_argument("unknown record kind");
    auto seq = id(p.at("lastUpdateId"));
    auto bids = parse_levels(p.at("bids")), asks = parse_levels(p.at("asks"));
    auto queued = std::move(pending_);
    reset();
    last_ = seq;
    update(bids_, bids);
    update(asks_, asks);
    if (bids.size() >= 1000 && !bids_.empty()) bid_floor_ = bids_.begin()->first;
    if (asks.size() >= 1000 && !asks_.empty()) ask_ceiling_ = asks_.rbegin()->first;
    std::string result = "await_bridge";
    for (auto& d : queued) {
        auto step = consume(std::move(d));
        if (step != "stale" && step != "buffered") result = step;
    }
    return result;
}
Json Book::view(const std::string& result) const {
    Json out{{"result", result}, {"trusted", live_}};
    if (live_) {
        out["u"] = *last_;
        out["bid"] = bids_.empty() ? Json(nullptr) : level(*bids_.rbegin());
        out["ask"] = asks_.empty() ? Json(nullptr) : level(*asks_.begin());
    }
    return out;
}
Json Book::levels() const {
    if (!live_) return nullptr;
    Json bids = Json::array(), asks = Json::array();
    for (auto i = bids_.rbegin(); i != bids_.rend(); ++i) bids.push_back(level(*i));
    for (const auto& row : asks_) asks.push_back(level(row));
    return {{"u", *last_}, {"bids", bids}, {"asks", asks}};
}
Json header(const std::string& source) {
    return {{"kind","header"},{"schema",1},{"market","Binance USD-M BTCUSDT"},{"source",source}};
}
void check_header(const Json& r) {
    auto source = r.at("source").get<std::string>();
    if ((source != "synthetic" && source != "exchange") || r != header(source))
        throw std::invalid_argument("unsupported journal header");
}
int replay(const char* path, std::optional<Id> drop, bool dump) {
    std::ifstream in(path);
    std::string line;
    if (!std::getline(in,line)) throw std::runtime_error("cannot read journal header");
    check_header(Json::parse(line));
    Book book;
    std::size_t n = 1;
    while (std::getline(in,line)) {
        ++n;
        try {
            if (line.size() > 2 * max_message) throw std::runtime_error("oversized record");
            auto r = Json::parse(line);
            if (drop && r.at("kind") == "diff" && r.at("payload").at("u") == *drop) {
                drop.reset();
                continue;
            }
            std::cout << book.view(book.accept(r)).dump() << '\n';
        } catch (const std::exception& e) {
            throw std::runtime_error("record " + std::to_string(n) + ": " + e.what());
        }
    }
    if (in.bad()) throw std::runtime_error("journal read failed");
    if (drop) throw std::runtime_error("specified update to drop was absent");
    if (dump) std::cout << Json{{"levels",book.levels()}}.dump() << '\n';
    return 0;
}
}
