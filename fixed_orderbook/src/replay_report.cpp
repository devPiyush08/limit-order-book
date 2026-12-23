#include "../include/OrderBook.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

namespace {

constexpr size_t   kDefaultBench = 100000, kMaxBench = 1000000;
constexpr size_t   kDefaultRange = 40, kMinRange = 4, kMaxRange = 30000;
constexpr size_t   kMaxWarnings = 20, kMaxBookTicks = size_t{1} << 20;
constexpr size_t   kChunkSize = 1000, kMinChunks = 10, kRuleW = 78;
constexpr uint64_t kClkReads = 10000;

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kSanitizer = true;
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
constexpr bool kSanitizer = true;
#  else
constexpr bool kSanitizer = false;
#  endif
#else
constexpr bool kSanitizer = false;
#endif

struct Palette {
    bool color { false }, uni { false };
    const char* accent() const { return color ? "\033[38;5;110m" : ""; }
    const char* base()   const { return color ? "\033[38;5;244m" : ""; }
    const char* text()   const { return color ? "\033[38;5;252m" : ""; }
    const char* muted()  const { return color ? "\033[38;5;245m" : ""; }
    const char* rule()   const { return color ? "\033[38;5;239m" : ""; }
    const char* pass()   const { return color ? "\033[38;5;108m" : ""; }
    const char* warn()   const { return color ? "\033[38;5;167m" : ""; }
    const char* reset()  const { return color ? "\033[0m"        : ""; }
    const char* blk()    const { return uni ? "\xe2\x96\x88" : "#"; }
    const char* hl()     const { return uni ? "\xe2\x94\x80" : "-"; }
    const char* lc()     const { return uni ? "\xe2\x94\x9c" : "|"; }
    const char* rc()     const { return uni ? "\xe2\x94\xa4" : "|"; }
    const char* bl()     const { return uni ? "\xe2\x94\x94" : "`"; }
    const char* br()     const { return uni ? "\xe2\x94\x98" : "'"; }
    const char* bt()     const { return uni ? "\xe2\x94\xb4" : "^"; }
    const char* dia()    const { return uni ? "\xe2\x97\x86" : "*"; }
};

bool isTty() {
#if defined(__unix__) || defined(__APPLE__)
    return isatty(STDOUT_FILENO) != 0;
#else
    return false;
#endif
}

std::string rep(const char* s, size_t n) {
    std::string o; o.reserve(n * 3);
    for (size_t i = 0; i < n; ++i) o += s;
    return o;
}

struct UInt128 {
    uint64_t hi { 0 }, lo { 0 };
    void addMul(uint64_t a, uint64_t b) {
        const uint64_t aL = a & 0xFFFFFFFFULL, aH = a >> 32;
        const uint64_t bL = b & 0xFFFFFFFFULL, bH = b >> 32;
        const uint64_t p0 = aL * bL, p1 = aL * bH, p2 = aH * bL, p3 = aH * bH;
        const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
        const uint64_t mLo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
        const uint64_t mHi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
        const uint64_t nLo = lo + mLo;
        hi += mHi + (nLo < lo ? 1ULL : 0ULL); lo = nLo;
    }
    bool operator==(const UInt128& o) const { return hi == o.hi && lo == o.lo; }
    bool operator!=(const UInt128& o) const { return !(*this == o); }
    long double toLD() const { return static_cast<long double>(hi) * 18446744073709551616.0L + static_cast<long double>(lo); }
};

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))  s.remove_suffix(1);
    return s;
}
std::string upper(std::string_view s) {
    std::string o; o.reserve(s.size());
    for (char c : s) o.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    return o;
}
std::vector<std::string_view> splitCsv(std::string_view line) {
    std::vector<std::string_view> o; size_t pos = 0;
    while (pos <= line.size()) {
        const size_t c = line.find(',', pos);
        if (c == std::string_view::npos) { o.push_back(trim(line.substr(pos))); break; }
        o.push_back(trim(line.substr(pos, c - pos))); pos = c + 1;
    }
    return o;
}
bool parseU64(std::string_view sv, uint64_t& out) {
    if (sv.empty()) return false;
    uint64_t v = 0;
    for (char c : sv) {
        if (c < '0' || c > '9') return false;
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (std::numeric_limits<uint64_t>::max() - d) / 10ULL) return false;
        v = v * 10ULL + d;
    }
    out = v; return true;
}
bool parseDecTicks(std::string_view sv, uint64_t scale, Price& out) {
    if (sv.empty() || scale == 0) return false;
    if (sv.front() == '+') sv.remove_prefix(1);
    if (sv.empty() || sv.front() == '-') return false;
    const size_t dot = sv.find('.');
    if (dot != std::string_view::npos && sv.find('.', dot + 1) != std::string_view::npos) return false;
    const std::string_view ip = (dot == std::string_view::npos) ? sv : sv.substr(0, dot);
    const std::string_view fp = (dot == std::string_view::npos) ? std::string_view{} : sv.substr(dot + 1);
    if (ip.empty() && fp.empty()) return false;
    uint64_t iv = 0;
    if (!ip.empty() && !parseU64(ip, iv)) return false;
    const uint64_t maxP = static_cast<uint64_t>(std::numeric_limits<Price>::max());
    if (iv > maxP / scale) return false;
    uint64_t ticks = iv * scale;
    if (!fp.empty()) {
        for (char c : fp) if (c < '0' || c > '9') return false;
        const size_t used = std::min<size_t>(fp.size(), 18);
        uint64_t num = 0, den = 1;
        for (size_t i = 0; i < used; ++i) {
            if (den > std::numeric_limits<uint64_t>::max() / 10ULL) break;
            num = num * 10ULL + static_cast<uint64_t>(fp[i] - '0'); den *= 10ULL;
        }
        UInt128 prod; prod.addMul(num, scale);
        uint64_t q = 0, r = 0;
        for (int b = 127; b >= 0; --b) {
            const uint64_t nb = (b >= 64) ? ((prod.hi >> (b - 64)) & 1ULL) : ((prod.lo >> b) & 1ULL);
            const bool ov = (r >> 63) != 0; r = (r << 1) | nb;
            if (ov || r >= den) { r -= den; if (b < 64) q |= (1ULL << b); }
        }
        if (r >= den - r) q++;
        if (q > maxP - ticks) return false;
        ticks += q;
    }
    out = static_cast<Price>(ticks); return true;
}

std::string fmtTicks(Price t, uint64_t scale) {
    if (scale == 0) return std::to_string(t);
    const bool neg = t < 0;
    const uint64_t a = neg ? (static_cast<uint64_t>(-(t + 1)) + 1ULL) : static_cast<uint64_t>(t);
    uint64_t tmp = scale; int dec = 0; bool p10 = true;
    while (tmp > 1) { if (tmp % 10 != 0) { p10 = false; break; } tmp /= 10; dec++; }
    std::ostringstream o; if (neg) o << '-';
    if (p10) {
        o << (a / scale);
        if (dec > 0) o << '.' << std::setw(dec) << std::setfill('0') << (a % scale);
    } else o << std::fixed << std::setprecision(4) << (static_cast<double>(t) / static_cast<double>(scale));
    return o.str();
}
std::string fmtNum(uint64_t n) {
    std::string s = std::to_string(n), o; o.reserve(s.size() + s.size() / 3);
    for (size_t i = 0; i < s.size(); ++i) { if (i && ((s.size() - i) % 3 == 0)) o.push_back(','); o.push_back(s[i]); }
    return o;
}
std::string fmtDur(uint64_t ns) {
    std::ostringstream o;
    if (ns < 1000000ULL) o << std::fixed << std::setprecision(1) << (static_cast<double>(ns) / 1e3) << "us";
    else                 o << std::fixed << std::setprecision(2) << (static_cast<double>(ns) / 1e6) << "ms";
    return o.str();
}
std::string fmtRate(double ops) {
    std::ostringstream o;
    if (ops >= 100000.0) o << std::fixed << std::setprecision(2) << (ops / 1e6) << "M/s";
    else                 o << std::fixed << std::setprecision(0) << ops << "/s";
    return o.str();
}
std::string fmtCompact(uint64_t n) {
    std::ostringstream o;
    if (n >= 1000000ULL) o << std::fixed << std::setprecision(1) << (static_cast<double>(n) / 1e6) << "M";
    else                 o << fmtNum(n);
    return o.str();
}
uint64_t probeClkNs() {
    using C = std::chrono::steady_clock;
    uint64_t mn = std::numeric_limits<uint64_t>::max();
    auto prev = C::now();
    for (uint64_t i = 0; i < kClkReads; ++i) {
        const auto cur = C::now();
        const uint64_t d = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(cur - prev).count());
        if (d > 0 && d < mn) mn = d;
        prev = cur;
    }
    return mn == std::numeric_limits<uint64_t>::max() ? 0 : mn;
}

struct Cli {
    std::string csvPath;
    size_t bench { kDefaultBench }, range { kDefaultRange };
    uint64_t seed { 42ULL }, scale { 100 };
    int rounds { 5 }, levels { 5 };
    bool compare { false }, strict { false }, noColor { false }, ascii { false }, help { false };
};
void usage(std::ostream& os) {
    os << "Usage: replay_report [orders.csv] [--bench N] [--range TICKS] [--seed S]\n"
       << "                     [--rounds R] [--levels N] [--tick-scale N]\n"
       << "                     [--compare-baseline] [--strict] [--no-color] [--ascii] [--help]\n";
}
bool parseCli(int argc, char* argv[], Cli& c) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]); uint64_t v = 0;
        if (a == "--help" || a == "-h")     { c.help = true; return true; }
        else if (a == "--compare-baseline") c.compare = true;
        else if (a == "--strict")           c.strict = true;
        else if (a == "--no-color")         c.noColor = true;
        else if (a == "--ascii")            c.ascii = true;
        else if (a == "--bench")      { if (++i >= argc || !parseU64(argv[i], v) || !v || v > kMaxBench) return false; c.bench = static_cast<size_t>(v); }
        else if (a == "--range")      { if (++i >= argc || !parseU64(argv[i], v) || v < kMinRange || v > kMaxRange) return false; c.range = static_cast<size_t>(v); }
        else if (a == "--seed")       { if (++i >= argc || !parseU64(argv[i], v)) return false; c.seed = v; }
        else if (a == "--rounds")     { if (++i >= argc || !parseU64(argv[i], v) || v < 1 || v > 21) return false; c.rounds = static_cast<int>(v); }
        else if (a == "--levels")     { if (++i >= argc || !parseU64(argv[i], v) || !v || v > 100) return false; c.levels = static_cast<int>(v); }
        else if (a == "--tick-scale") { if (++i >= argc || !parseU64(argv[i], v) || !v) return false; c.scale = v; }
        else if (!a.empty() && a.front() == '-') return false;
        else if (c.csvPath.empty()) c.csvPath = std::string(a);
        else return false;
    }
    return true;
}

enum class Action : uint8_t { ADD, CANCEL, MODIFY };
struct Event { Timestamp ts { 0 }; Action action { Action::ADD }; OrderId id { kInvalidOrderId }; Side side { Side::BUY }; OrderType type { OrderType::LIMIT }; Price price { 0 }; Quantity qty { 0 }; };
struct Meta {
    std::string src; size_t skipped { 0 }, bad { 0 }; bool nonMono { false }, hasPx { false };
    Price minPx { 0 }, maxPx { 0 }; std::unordered_set<Price> ticks;
    void note(Price px) {
        if (px <= 0) return; ticks.insert(px);
        if (!hasPx) { minPx = maxPx = px; hasPx = true; }
        else { minPx = std::min(minPx, px); maxPx = std::max(maxPx, px); }
    }
};

bool pAct(std::string_view s, Action& o)    { auto u=upper(s); if(u=="ADD"){o=Action::ADD;return true;} if(u=="CANCEL"){o=Action::CANCEL;return true;} if(u=="MODIFY"){o=Action::MODIFY;return true;} return false; }
bool pSide(std::string_view s, Side& o)     { auto u=upper(s); if(u=="BUY"||u=="BID"){o=Side::BUY;return true;} if(u=="SELL"||u=="ASK"){o=Side::SELL;return true;} return false; }
bool pType(std::string_view s, OrderType& o){ auto u=upper(s); if(u=="LIMIT"){o=OrderType::LIMIT;return true;} if(u=="MARKET"){o=OrderType::MARKET;return true;} if(u=="IOC"){o=OrderType::IOC;return true;} if(u=="FOK"){o=OrderType::FOK;return true;} return false; }

bool loadCsv(const Cli& c, std::vector<Event>& evs, Meta& m) {
    std::ifstream f(c.csvPath);
    if (!f.is_open()) { std::cerr << "Error: cannot open '" << c.csvPath << "'\n"; return false; }
    m.src = c.csvPath;
    static const char* const kH[7] = {"TIMESTAMP_NS","ACTION","ORDER_ID","SIDE","TYPE","PRICE","QTY"};
    bool hdr = false, first = true, hasTs = false; Timestamp lastTs = 0; size_t ln = 0, sup = 0;
    auto bad = [&](const char* msg) {
        if (++m.bad <= kMaxWarnings) std::cerr << "Warning [line " << ln << "]: " << msg << "\n";
        else sup++;
        return !c.strict;
    };
    std::string line;
    while (std::getline(f, line)) {
        ln++;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first && line.size() >= 3 && static_cast<unsigned char>(line[0])==0xEF &&
            static_cast<unsigned char>(line[1])==0xBB && static_cast<unsigned char>(line[2])==0xBF) line.erase(0, 3);
        first = false;
        const auto sv = trim(line);
        if (sv.empty() || sv.front() == '#') { m.skipped++; continue; }
        const auto cols = splitCsv(sv);
        if (!hdr) {
            if (cols.size() != 7) { std::cerr << "Error: invalid header\n"; return false; }
            for (size_t i = 0; i < 7; ++i) if (upper(cols[i]) != kH[i]) { std::cerr << "Error: invalid header\n"; return false; }
            hdr = true; continue;
        }
        if (cols.size() != 7) { if (!bad("expected 7 cols")) return false; continue; }
        Event ev;
        if (!parseU64(cols[0], ev.ts) || !pAct(cols[1], ev.action) || !parseU64(cols[2], ev.id)) {
            if (!bad("bad ts/action/id")) return false; continue;
        }
        if (ev.action == Action::ADD) {
            if (!pSide(cols[3], ev.side) || !pType(cols[4], ev.type)) { if (!bad("bad side/type")) return false; continue; }
            if (ev.type == OrderType::MARKET) {
                if (cols[5].empty() || cols[5]=="-" || cols[5]=="0" || cols[5]=="0.0" || cols[5]=="0.00") ev.price = 0;
                else if (!parseDecTicks(cols[5], c.scale, ev.price)) { if (!bad("bad MKT px")) return false; continue; }
            } else if (!parseDecTicks(cols[5], c.scale, ev.price)) { if (!bad("bad px")) return false; continue; }
            if (!parseU64(cols[6], ev.qty) || ev.qty == 0) { if (!bad("qty must be >0")) return false; continue; }
        } else if (ev.action == Action::CANCEL) {
            if ((!cols[3].empty()&&cols[3]!="-"&&!pSide(cols[3],ev.side)) ||
                (!cols[4].empty()&&cols[4]!="-"&&!pType(cols[4],ev.type)) ||
                (!cols[5].empty()&&cols[5]!="-"&&!parseDecTicks(cols[5],c.scale,ev.price)) ||
                (!cols[6].empty()&&cols[6]!="-"&&!parseU64(cols[6],ev.qty))) { if (!bad("bad CANCEL")) return false; continue; }
        } else {
            if ((!cols[3].empty()&&cols[3]!="-"&&!pSide(cols[3],ev.side)) ||
                (!cols[4].empty()&&cols[4]!="-"&&!pType(cols[4],ev.type))) { if (!bad("bad MODIFY")) return false; continue; }
            if (cols[6].empty() || cols[6]=="-") ev.qty = 0;
            else if (!parseU64(cols[6], ev.qty)) { if (!bad("bad MODIFY qty")) return false; continue; }
            if (ev.qty == 0 && (cols[5].empty() || cols[5]=="-")) ev.price = 0;
            else if (!parseDecTicks(cols[5], c.scale, ev.price)) { if (!bad("bad MODIFY px")) return false; continue; }
        }
        if (hasTs && ev.ts < lastTs) m.nonMono = true;
        lastTs = ev.ts; hasTs = true;
        if ((ev.action == Action::ADD && ev.type != OrderType::MARKET) || ev.action == Action::MODIFY) m.note(ev.price);
        evs.push_back(ev);
    }
    if (sup) std::cerr << "... " << sup << " more warnings suppressed\n";
    if (!hdr || evs.empty()) { std::cerr << "Error: missing header or no valid events\n"; return false; }
    return true;
}

void genBench(const Cli& c, std::vector<Event>& evs, Meta& m) {
    evs.clear(); evs.reserve(c.bench);
    m.src = "bench " + fmtCompact(c.bench) + " | seed " + std::to_string(c.seed);
    const Price half = static_cast<Price>(c.range / 2);
    const Price lo = std::max<Price>(1, 15000 - half), hi = lo + static_cast<Price>(c.range);
    std::mt19937_64 rng(c.seed);
    std::uniform_int_distribution<int> rD(0, 99), sD(0, 1);
    std::uniform_int_distribution<Price> pD(lo, hi);
    std::uniform_int_distribution<Quantity> qD(1, 100);
    std::vector<OrderId> live; live.reserve(std::min<size_t>(c.bench, 4096));
    OrderId nextId = 1; Timestamp ts = 1700000000000000000ULL;
    for (size_t i = 0; i < c.bench; ++i) {
        Event ev; ev.ts = ts; ts += 1000ULL;
        const int r = rD(rng);
        if (live.empty() || r < 52) {
            ev.action = Action::ADD; ev.id = nextId++; ev.type = OrderType::LIMIT;
            ev.side = sD(rng) ? Side::SELL : Side::BUY; ev.price = pD(rng); ev.qty = qD(rng);
            if (live.size() < 4096) live.push_back(ev.id);
            else live[std::uniform_int_distribution<size_t>(0, live.size() - 1)(rng)] = ev.id;
            m.note(ev.price);
        } else if (r < 74) {
            const size_t idx = std::uniform_int_distribution<size_t>(0, live.size() - 1)(rng);
            ev.action = Action::CANCEL; ev.id = live[idx]; live[idx] = live.back(); live.pop_back();
        } else if (r < 90) {
            const size_t idx = std::uniform_int_distribution<size_t>(0, live.size() - 1)(rng);
            ev.action = Action::MODIFY; ev.id = live[idx]; ev.price = pD(rng); ev.qty = qD(rng); m.note(ev.price);
        } else {
            ev.action = Action::ADD; ev.id = nextId++; ev.side = sD(rng) ? Side::SELL : Side::BUY;
            const int t = r % 3;
            ev.type = (t == 0) ? OrderType::MARKET : (t == 1) ? OrderType::IOC : OrderType::FOK;
            ev.price = (ev.type == OrderType::MARKET) ? 0 : pD(rng); ev.qty = qD(rng);
            if (ev.type != OrderType::MARKET) m.note(ev.price);
        }
        evs.push_back(ev);
    }
}

class NaiveBook {
public:
    using TradeFn = std::function<void(Price, Quantity)>;
    NaiveBook(size_t maxOrd, Price minPx, size_t nTicks)
        : maxOrd_(maxOrd), minPx_(minPx), maxPx_(minPx + static_cast<Price>((nTicks ? nTicks : 65536) - 1)) { index_.reserve(maxOrd); }
    void onTrade(TradeFn fn) { tradeFn_ = std::move(fn); }
    OrderResult addOrder(OrderId id, Side side, Price px, Quantity qty, OrderType type) {
        if (id == kInvalidOrderId || qty == 0) return { kInvalidOrderId, OrderStatus::REJECTED };
        if (type != OrderType::MARKET && (px < minPx_ || px > maxPx_)) return { kInvalidOrderId, OrderStatus::REJECTED };
        if (index_.find(id) != index_.end()) return { kInvalidOrderId, OrderStatus::REJECTED };
        if (type == OrderType::LIMIT && index_.size() >= maxOrd_) return { kInvalidOrderId, OrderStatus::REJECTED };
        NO o { id, side, px, qty, 0, OrderStatus::NEW };
        if (type == OrderType::MARKET) o.px = (side == Side::BUY) ? std::numeric_limits<Price>::max() : std::numeric_limits<Price>::min();
        if (type == OrderType::FOK && !(side == Side::BUY ? hasLiq(asks_, side, o.px, o.qty) : hasLiq(bids_, side, o.px, o.qty)))
            return { id, OrderStatus::CANCELLED };
        match(o);
        if (o.filled < o.qty) {
            if (type == OrderType::MARKET || type == OrderType::IOC || type == OrderType::FOK) return { id, OrderStatus::CANCELLED };
            o.st = o.filled ? OrderStatus::PARTIAL : OrderStatus::NEW; rest(o);
        }
        return { id, o.st };
    }
    bool cancelOrder(OrderId id) {
        auto it = index_.find(id); if (it == index_.end()) return false;
        const Loc l = it->second;
        if (l.side == Side::BUY) { l.bIt->second.qty -= l.oIt->rem(); l.bIt->second.lst.erase(l.oIt); if (l.bIt->second.lst.empty()) bids_.erase(l.bIt); }
        else                     { l.aIt->second.qty -= l.oIt->rem(); l.aIt->second.lst.erase(l.oIt); if (l.aIt->second.lst.empty()) asks_.erase(l.aIt); }
        index_.erase(it); return true;
    }
    OrderResult modifyOrder(OrderId id, Price np, Quantity nq) {
        auto it = index_.find(id); if (it == index_.end()) return { kInvalidOrderId, OrderStatus::REJECTED };
        if (nq == 0) { cancelOrder(id); return { id, OrderStatus::CANCELLED }; }
        if (np < minPx_ || np > maxPx_) return { kInvalidOrderId, OrderStatus::REJECTED };
        const Loc l = it->second; NO& live = *(l.oIt); const Quantity rem = live.rem();
        if (np == live.px && nq <= rem) {
            const Quantity d = rem - nq;
            if (d) { live.qty -= d; (l.side == Side::BUY ? l.bIt->second.qty : l.aIt->second.qty) -= d; }
            return { id, live.st };
        }
        NO o = live;
        if (l.side == Side::BUY) { l.bIt->second.qty -= rem; l.bIt->second.lst.erase(l.oIt); if (l.bIt->second.lst.empty()) bids_.erase(l.bIt); }
        else                     { l.aIt->second.qty -= rem; l.aIt->second.lst.erase(l.oIt); if (l.aIt->second.lst.empty()) asks_.erase(l.aIt); }
        index_.erase(it); o.px = np; o.qty = nq; o.filled = 0; o.st = OrderStatus::NEW;
        match(o); if (o.filled < o.qty) { o.st = o.filled ? OrderStatus::PARTIAL : OrderStatus::NEW; rest(o); }
        return { id, o.st };
    }
    Price bestBid() const { return bids_.empty() ? 0 : bids_.begin()->first; }
    Price bestAsk() const { return asks_.empty() ? 0 : asks_.begin()->first; }
private:
    struct NO { OrderId id; Side side; Price px; Quantity qty, filled; OrderStatus st; Quantity rem() const { return qty - filled; } };
    struct NL { Quantity qty { 0 }; std::list<NO> lst; };
    using BM = std::map<Price, NL, std::greater<Price>>;
    using AM = std::map<Price, NL, std::less<Price>>;
    struct Loc { Side side; BM::iterator bIt; AM::iterator aIt; std::list<NO>::iterator oIt; };
    size_t maxOrd_; Price minPx_, maxPx_; BM bids_; AM asks_;
    std::unordered_map<OrderId, Loc> index_; TradeFn tradeFn_;
    template<typename M> static bool hasLiq(const M& m, Side s, Price lmt, Quantity need) {
        Quantity av = 0;
        for (const auto& kv : m) { if ((s == Side::BUY) ? (lmt < kv.first) : (lmt > kv.first)) break; if (kv.second.qty >= need - av) return true; av += kv.second.qty; }
        return false;
    }
    void match(NO& a) { if (a.side == Side::BUY) ms(a, asks_); else ms(a, bids_); }
    template<typename M> void ms(NO& a, M& bk) {
        while (a.filled < a.qty && !bk.empty()) {
            auto it = bk.begin(); const Price px = it->first;
            if ((a.side == Side::BUY) ? (a.px < px) : (a.px > px)) break;
            auto& lst = it->second.lst;
            while (a.filled < a.qty && !lst.empty()) {
                NO& p = lst.front(); const Quantity f = std::min(a.rem(), p.rem());
                a.filled += f; p.filled += f; it->second.qty -= f;
                if (tradeFn_) tradeFn_(px, f);
                if (p.filled >= p.qty) { index_.erase(p.id); lst.pop_front(); } else p.st = OrderStatus::PARTIAL;
                a.st = (a.filled >= a.qty) ? OrderStatus::FILLED : OrderStatus::PARTIAL;
            }
            if (lst.empty()) bk.erase(it);
        }
    }
    void rest(const NO& o) {
        Loc l { o.side, bids_.end(), asks_.end(), {} };
        if (o.side == Side::BUY) { auto r = bids_.emplace(o.px, NL{}); l.bIt = r.first; r.first->second.qty += o.rem(); r.first->second.lst.push_back(o); l.oIt = std::prev(r.first->second.lst.end()); }
        else                     { auto r = asks_.emplace(o.px, NL{}); l.aIt = r.first; r.first->second.qty += o.rem(); r.first->second.lst.push_back(o); l.oIt = std::prev(r.first->second.lst.end()); }
        index_[o.id] = l;
    }
};

struct RunStats {
    uint64_t ns { 0 }, trades { 0 }, vol { 0 }; UInt128 notional{}; bool hasTr { false };
    Price minPx { 0 }, maxPx { 0 }, bb { 0 }, ba { 0 };
    uint64_t lmt { 0 }, mkt { 0 }, ioc { 0 }, fok { 0 }, mod { 0 }, cncl { 0 };
    uint64_t addRej { 0 }, modRej { 0 }, cnclFail { 0 }, oor { 0 };
};

RunStats runFast(const std::vector<Event>& evs, size_t maxOrd, Price minPx, size_t ticks, bool det) {
    RunStats rs; auto b = std::make_unique<OrderBook>("REPLAY", maxOrd, minPx, ticks);
    const Price maxPx = b->maxPrice();
    b->onTrade([&rs](const Trade& t) {
        rs.trades++; rs.vol += t.qty; rs.notional.addMul(static_cast<uint64_t>(t.price), t.qty);
        if (!rs.hasTr) { rs.minPx = rs.maxPx = t.price; rs.hasTr = true; }
        else { rs.minPx = std::min(rs.minPx, t.price); rs.maxPx = std::max(rs.maxPx, t.price); }
    });
    const auto t0 = std::chrono::steady_clock::now();
    for (const Event& e : evs) {
        if (e.action == Action::ADD) {
            const auto r = b->addOrder(e.id, e.side, e.price, e.qty, e.type);
            if (det) {
                (e.type==OrderType::LIMIT ? rs.lmt : e.type==OrderType::MARKET ? rs.mkt : e.type==OrderType::IOC ? rs.ioc : rs.fok)++;
                if (r.status == OrderStatus::REJECTED) { rs.addRej++; if (e.type != OrderType::MARKET && (e.price < minPx || e.price > maxPx)) rs.oor++; }
            }
        } else if (e.action == Action::CANCEL) {
            const bool ok = b->cancelOrder(e.id); if (det) { rs.cncl++; if (!ok) rs.cnclFail++; }
        } else {
            const auto r = b->modifyOrder(e.id, e.price, e.qty);
            if (det) { rs.mod++; if (r.status == OrderStatus::REJECTED) { rs.modRej++; if (e.qty && (e.price < minPx || e.price > maxPx)) rs.oor++; } }
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    rs.ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    rs.bb = b->bestBid(); rs.ba = b->bestAsk(); return rs;
}

RunStats runNaive(const std::vector<Event>& evs, size_t maxOrd, Price minPx, size_t ticks) {
    RunStats rs; auto nb = std::make_unique<NaiveBook>(maxOrd, minPx, ticks);
    nb->onTrade([&rs](Price px, Quantity q) { rs.trades++; rs.vol += q; rs.notional.addMul(static_cast<uint64_t>(px), q); });
    const auto t0 = std::chrono::steady_clock::now();
    for (const Event& e : evs) {
        if (e.action == Action::ADD) nb->addOrder(e.id, e.side, e.price, e.qty, e.type);
        else if (e.action == Action::CANCEL) nb->cancelOrder(e.id);
        else nb->modifyOrder(e.id, e.price, e.qty);
    }
    const auto t1 = std::chrono::steady_clock::now();
    rs.ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    rs.bb = nb->bestBid(); rs.ba = nb->bestAsk(); return rs;
}

struct Inv { bool uncrossed { true }, poolOk { false }; size_t live { 0 }; };
Inv runInv(const std::vector<Event>& evs, size_t maxOrd, Price minPx, size_t ticks, std::unique_ptr<OrderBook>& out) {
    Inv iv; auto b = std::make_unique<OrderBook>("REPLAY", maxOrd, minPx, ticks);
    std::unordered_set<OrderId> live; live.reserve(std::min<size_t>(maxOrd, evs.size() + 64));
    b->onOrderUpdate([&live](const Order& o) { if (o.status==OrderStatus::FILLED || o.status==OrderStatus::CANCELLED) live.erase(o.id); });
    for (const Event& e : evs) {
        if (e.action == Action::ADD) {
            const auto r = b->addOrder(e.id, e.side, e.price, e.qty, e.type);
            if (r.status == OrderStatus::NEW || r.status == OrderStatus::PARTIAL) live.insert(e.id);
        } else if (e.action == Action::CANCEL) { if (b->cancelOrder(e.id)) live.erase(e.id); }
        else {
            const auto r = b->modifyOrder(e.id, e.price, e.qty);
            if (r.status==OrderStatus::CANCELLED || r.status==OrderStatus::FILLED) live.erase(e.id);
            else if (r.status==OrderStatus::NEW || r.status==OrderStatus::PARTIAL) live.insert(e.id);
        }
        if (b->spread().has_value() && b->bestBid() >= b->bestAsk()) iv.uncrossed = false;
    }
    iv.live = live.size();
    iv.poolOk = (b->poolInUse() == iv.live) && (b->poolInUse() + b->poolFree() == b->poolCapacity());
    out = std::move(b); return iv;
}

struct Chunks { std::vector<double> v; double p50 { 0 }, p95 { 0 }, p99 { 0 }; };
template<typename Fn> Chunks timeChunks(size_t fullCount, Fn&& fn) {
    Chunks cs; cs.v.reserve(fullCount);
    for (size_t ch = 0; ch < fullCount; ++ch) {
        const size_t base = ch * kChunkSize;
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t j = 0; j < kChunkSize; ++j) fn(base + j);
        const auto t1 = std::chrono::steady_clock::now();
        cs.v.push_back(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) / static_cast<double>(kChunkSize));
    }
    auto s = cs.v; std::sort(s.begin(), s.end());
    auto pct = [&](double p) { return s[std::min(static_cast<size_t>((p / 100.0) * s.size()), s.size() - 1)]; };
    cs.p50 = pct(50.0); cs.p95 = pct(95.0); cs.p99 = pct(99.0); return cs;
}

void printBanner(const Palette& p) {
    static const char* const kR[8] = {
        " #####   ######   ######   #######  ######   ######    #####    #####   ##   ##",
        "##   ##  ##   ##  ##   ##  ##       ##   ##  ##   ##  ##   ##  ##   ##  ##  ## ",
        "##   ##  ##   ##  ##   ##  ##       ##   ##  ##   ##  ##   ##  ##   ##  ## ##  ",
        "##   ##  ######   ##   ##  ######   ██████   ██████   ##   ##  ##   ##  ####   ",
        "##   ##  ## ##    ##   ##  ##       ## ██    ██   ##  ##   ##  ##   ##  ## ##  ",
        "##   ##  ##  ##   ##   ##  ##       ##  ██   ██   ██  ##   ##  ##   ##  ##  ## ",
        "##   ##  ##   ##  ##   ##  ##       ##   ██  ██   ██  ##   ##  ##   ##  ##   ##",
        " #####   ##   ██  ######   #######  ##   ██  ######    #####    #####   ##   ██"
    };
    const char* b = p.blk();
    std::cout << "\n";
    for (const char* row : kR) {
        std::cout << p.accent();
        for (size_t i = 0; row[i] != '\0'; ) {
            if (row[i] == '#') { std::cout << b; ++i; }
            else if (static_cast<unsigned char>(row[i]) == 0xE2) { std::cout << b; i += 3; }
            else { std::cout << ' '; ++i; }
        }
        std::cout << p.reset() << "\n";
    }
    std::cout << p.rule() << rep(p.hl(), kRuleW) << p.reset() << "\n";
}

void section(const Palette& p, const std::string& hdr) {
    std::cout << "\n" << p.accent() << hdr << p.reset() << "\n";
}

uint64_t medU64(std::vector<uint64_t> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; }

void printCandle(const Palette& p, const char* lbl, uint64_t mn, uint64_t md, uint64_t mx,
                 double aMin, double aMax, double maxJit, const char* col) {
    constexpr size_t W = 28;
    auto pos = [&](double v) {
        return (aMax <= aMin) ? (W / 2) : static_cast<size_t>(std::clamp((v - aMin) / (aMax - aMin), 0.0, 1.0) * (W - 1) + 0.5);
    };
    const size_t iMn = pos(static_cast<double>(mn)), iMd = pos(static_cast<double>(md)), iMx = pos(static_cast<double>(mx));
    std::cout << "  " << p.text() << std::left << std::setw(3) << lbl << p.reset() << " " << p.rule() << (p.uni ? "\xe2\x94\x82" : "|") << p.reset();
    for (size_t i = 0; i < W; ++i) {
        if (iMn == iMx) {
            std::cout << (i == iMd ? (std::string(col) + p.dia() + p.reset()) : " ");
        } else if (iMx - iMn == 1) {
            if (i == iMn)      std::cout << p.muted() << (p.uni ? p.lc() : "[") << p.reset();
            else if (i == iMx) std::cout << p.muted() << (p.uni ? p.rc() : "]") << p.reset();
            else               std::cout << ' ';
        } else {
            if (i == iMd && i > iMn && i < iMx) std::cout << col << p.blk() << p.reset();
            else if (i == iMn)                  std::cout << p.muted() << p.lc() << p.reset();
            else if (i == iMx)                  std::cout << p.muted() << p.rc() << p.reset();
            else if (i > iMn && i < iMx)        std::cout << p.rule() << p.hl() << p.reset();
            else                                std::cout << ' ';
        }
    }
    const double jit = md ? (100.0 * static_cast<double>(mx - mn) / static_cast<double>(md)) : 0.0;
    const size_t jLen = (maxJit > 0.0 && jit > 0.0) ? std::max<size_t>(1, static_cast<size_t>((jit / maxJit) * 6.0)) : 0;
    std::cout << p.rule() << (p.uni ? "\xe2\x94\x82" : "|") << p.reset() << " "
              << p.muted() << fmtDur(mn) << "/" << p.text() << fmtDur(md) << p.muted() << "/" << fmtDur(mx)
              << "  " << std::right << std::setw(4) << std::fixed << std::setprecision(1) << jit << "% "
              << col << rep(p.blk(), jLen) << p.reset() << "\n";
}

} // namespace

int main(int argc, char* argv[]) {
    Cli c;
    if (!parseCli(argc, argv, c)) { usage(std::cerr); return 1; }
    if (c.help) { usage(std::cout); return 0; }
    const char* nc = std::getenv("NO_COLOR");
    const bool tty = isTty();
    Palette p { tty && !c.noColor && !(nc && nc[0] != '\0'), tty && !c.ascii };
    const uint64_t clkRes = probeClkNs();

    std::vector<Event> evs; Meta meta;
    if (!c.csvPath.empty()) { if (!loadCsv(c, evs, meta)) return 1; }
    else genBench(c, evs, meta);

    Price bookMin = OrderBook::kDefaultMinPrice; size_t bookTicks = OrderBook::kDefaultNumTicks;
    if (meta.hasPx) {
        const uint64_t span = static_cast<uint64_t>(meta.maxPx - meta.minPx) + 1ULL;
        if (meta.minPx >= 0 && meta.maxPx < static_cast<Price>(OrderBook::kDefaultNumTicks)) { bookMin = 0; bookTicks = OrderBook::kDefaultNumTicks; }
        else if (span <= OrderBook::kDefaultNumTicks) { const Price pad = static_cast<Price>((OrderBook::kDefaultNumTicks - span) / 2); bookMin = meta.minPx > pad ? meta.minPx - pad : 0; bookTicks = OrderBook::kDefaultNumTicks; }
        else { bookMin = meta.minPx; bookTicks = std::min<size_t>(static_cast<size_t>(span), kMaxBookTicks); }
    }
    const size_t maxOrd = std::max<size_t>(kDefaultMaxOrders, evs.size() + 64);

    const RunStats det = runFast(evs, maxOrd, bookMin, bookTicks, true); // also warms OrderBook
    if (c.compare) (void)runNaive(evs, maxOrd, bookMin, bookTicks);      // warmup

    std::vector<uint64_t> fT, nT; fT.reserve(static_cast<size_t>(c.rounds)); nT.reserve(static_cast<size_t>(c.rounds));
    RunStats lastN;
    for (int i = 0; i < c.rounds; ++i) {
        if (!c.compare) fT.push_back(runFast(evs, maxOrd, bookMin, bookTicks, false).ns);
        else if (i % 2 == 0) { fT.push_back(runFast(evs, maxOrd, bookMin, bookTicks, false).ns); lastN = runNaive(evs, maxOrd, bookMin, bookTicks); nT.push_back(lastN.ns); }
        else { lastN = runNaive(evs, maxOrd, bookMin, bookTicks); nT.push_back(lastN.ns); fT.push_back(runFast(evs, maxOrd, bookMin, bookTicks, false).ns); }
    }

    std::unique_ptr<OrderBook> fb;
    const Inv inv = runInv(evs, maxOrd, bookMin, bookTicks, fb);
    const bool diffOk = !c.compare || (lastN.trades==det.trades && lastN.vol==det.vol && lastN.notional==det.notional && lastN.bb==det.bb && lastN.ba==det.ba);

    // ── Banner & 2-Line Header Strip ─────────────────────────────────────────
    printBanner(p);
    std::cout << p.muted() << meta.src << " | " << fmtNum(evs.size()) << " ev | ";
    if (c.csvPath.empty()) std::cout << "range " << c.range << " (" << meta.ticks.size() << "t)";
    else std::cout << "csv skip=" << meta.skipped << " bad=" << meta.bad << (meta.nonMono ? " nonmono" : "");
    std::cout << " | r=" << c.rounds << " | clk ~" << clkRes << "ns | 1/" << c.scale << p.reset() << "\n";

    std::cout << (inv.uncrossed ? p.pass() : p.warn()) << (inv.uncrossed ? "[PASS]" : "[FAIL]") << p.reset() << " uncrossed   "
              << (inv.poolOk ? p.pass() : p.warn()) << (inv.poolOk ? "[PASS]" : "[FAIL]") << p.reset()
              << " pool " << fmtNum(fb->poolInUse()) << "==" << fmtNum(inv.live);
    if (c.compare) std::cout << "   " << (diffOk ? p.pass() : p.warn()) << (diffOk ? "[PASS]" : "[FAIL]") << p.reset() << " parity";
    std::cout << "\n";
    if (kSanitizer) std::cout << p.warn() << "[warn] sanitizer build active" << p.reset() << "\n";

    // ── SPEED ────────────────────────────────────────────────────────────────
    section(p, "SPEED  (med | min..max | rate | ns/op)");
    const uint64_t fMed = medU64(fT), fMin = *std::min_element(fT.begin(), fT.end()), fMax = *std::max_element(fT.begin(), fT.end());
    const double nEv = static_cast<double>(evs.size());
    const double fOps = fMed ? (nEv / (static_cast<double>(fMed) / 1e9)) : 0.0, fNs = nEv > 0 ? (static_cast<double>(fMed) / nEv) : 0.0;
    uint64_t nMed = 0, nMin = 0, nMax = 0; double nOps = 0.0, nNs = 0.0;
    if (c.compare) {
        nMed = medU64(nT); nMin = *std::min_element(nT.begin(), nT.end()); nMax = *std::max_element(nT.begin(), nT.end());
        nOps = nMed ? (nEv / (static_cast<double>(nMed) / 1e9)) : 0.0; nNs = nEv > 0 ? (static_cast<double>(nMed) / nEv) : 0.0;
    }
    const double mxOps = c.compare ? std::max(fOps, nOps) : fOps;
    auto spRow = [&](const char* lbl, uint64_t md, uint64_t mn, uint64_t mx, double ops, double nsOp, const char* col, const std::string& tail) {
        const size_t bl = mxOps > 0 ? std::max<size_t>(1, static_cast<size_t>((ops / mxOps) * 18.0)) : 0;
        std::cout << "  " << p.text() << lbl << "  " << std::right << std::setw(8) << fmtDur(md)
                  << "  " << p.muted() << std::setw(17) << (fmtDur(mn) + ".." + fmtDur(mx))
                  << "  " << p.text() << std::setw(9) << fmtRate(ops)
                  << "  " << std::setw(5) << std::fixed << std::setprecision(1) << nsOp << "ns  "
                  << col << rep(p.blk(), bl) << p.reset() << tail << "\n";
    };
    spRow("OB", fMed, fMin, fMax, fOps, fNs, p.accent(), "");
    if (c.compare) {
        const double ratio = fNs > 0 ? (nNs / fNs) : 1.0;
        std::ostringstream t; t << "  " << p.muted() << "ratio " << p.text() << std::fixed << std::setprecision(2) << ratio << "x ";
        if (std::abs(ratio - 1.0) <= 0.02) t << p.muted() << "tied";
        else if (ratio > 1.0) t << p.accent() << std::setprecision(0) << (100.0 * (nNs - fNs) / nNs) << "% OB faster";
        else t << p.base() << std::setprecision(0) << (100.0 * (fNs - nNs) / fNs) << "% NM faster";
        t << p.reset();
        spRow("NM", nMed, nMin, nMax, nOps, nNs, p.base(), t.str());
    }

    // ── STABILITY ────────────────────────────────────────────────────────────
    section(p, "STABILITY  (min/med/max | jitter%)");
    const double aMin = static_cast<double>(c.compare ? std::min(fMin, nMin) : fMin);
    const double aMax = static_cast<double>(c.compare ? std::max(fMax, nMax) : fMax);
    const double fJit = fMed ? (100.0 * static_cast<double>(fMax - fMin) / static_cast<double>(fMed)) : 0.0;
    const double nJit = (c.compare && nMed) ? (100.0 * static_cast<double>(nMax - nMin) / static_cast<double>(nMed)) : 0.0;
    const double maxJ = std::max({ 0.1, fJit, nJit });
    printCandle(p, "OB", fMin, fMed, fMax, aMin, aMax, maxJ, p.accent());
    if (c.compare) printCandle(p, "NM", nMin, nMed, nMax, aMin, aMax, maxJ, p.base());
    std::cout << "      " << p.rule() << p.bl() << rep(p.hl(), 13) << p.bt() << rep(p.hl(), 14) << p.br() << p.reset() << "\n"
              << "      " << p.muted() << std::left << std::setw(11) << fmtDur(static_cast<uint64_t>(aMin))
              << std::setw(11) << fmtDur(static_cast<uint64_t>((aMin + aMax) * 0.5))
              << fmtDur(static_cast<uint64_t>(aMax)) << p.reset() << "\n";

    // ── LATENCY ──────────────────────────────────────────────────────────────
    const size_t fullChunks = evs.size() / kChunkSize;
    if (!c.compare || fullChunks < kMinChunks) {
        section(p, "LATENCY  skipped (" + std::to_string(fullChunks) + " full chunks; need >= " + std::to_string(kMinChunks) + ")");
    } else {
        auto obB = std::make_unique<OrderBook>("L", maxOrd, bookMin, bookTicks);
        uint64_t st = 0, sv = 0; UInt128 sn{};
        obB->onTrade([&](const Trade& t) { st++; sv += t.qty; sn.addMul(static_cast<uint64_t>(t.price), t.qty); });
        const Chunks obC = timeChunks(fullChunks, [&](size_t j) {
            const Event& e = evs[j];
            if (e.action==Action::ADD) obB->addOrder(e.id, e.side, e.price, e.qty, e.type);
            else if (e.action==Action::CANCEL) obB->cancelOrder(e.id);
            else obB->modifyOrder(e.id, e.price, e.qty);
        });
        auto nmB = std::make_unique<NaiveBook>(maxOrd, bookMin, bookTicks);
        nmB->onTrade([&](Price px, Quantity q) { st++; sv += q; sn.addMul(static_cast<uint64_t>(px), q); });
        const Chunks nmC = timeChunks(fullChunks, [&](size_t j) {
            const Event& e = evs[j];
            if (e.action==Action::ADD) nmB->addOrder(e.id, e.side, e.price, e.qty, e.type);
            else if (e.action==Action::CANCEL) nmB->cancelOrder(e.id);
            else nmB->modifyOrder(e.id, e.price, e.qty);
        });
        (void)st; (void)sv; (void)sn;

        std::ostringstream lh;
        lh << "LATENCY  (1,000-ev chunks, ns/ev)  OB p50=" << std::fixed << std::setprecision(0)
           << obC.p50 << " p95=" << obC.p95 << " p99=" << obC.p99
           << " | NM p50=" << nmC.p50 << " p95=" << nmC.p95 << " p99=" << nmC.p99;
        section(p, lh.str());

        const double loB = std::min(*std::min_element(obC.v.begin(), obC.v.end()), *std::min_element(nmC.v.begin(), nmC.v.end()));
        const double hiB = std::max(obC.p99, nmC.p99);
        const double step = (hiB > loB) ? ((hiB - loB) / 5.0) : 1.0;
        std::array<size_t, 6> hO{}, hN{};
        auto bin = [&](double v) -> size_t { return v >= hiB ? 5 : v <= loB ? 0 : std::min<size_t>(4, static_cast<size_t>((v - loB) / step)); };
        for (double v : obC.v) hO[bin(v)]++;
        for (double v : nmC.v) hN[bin(v)]++;
        size_t mxB = 1; for (size_t i = 0; i < 6; ++i) mxB = std::max({ mxB, hO[i], hN[i] });
        const double fc = static_cast<double>(fullChunks);
        for (size_t i = 0; i < 6; ++i) {
            std::ostringstream lb; lb << std::fixed << std::setprecision(0);
            if (i < 5) lb << (loB + step * static_cast<double>(i)) << "-" << (loB + step * static_cast<double>(i + 1));
            else       lb << ">=" << hiB;
            const size_t lO = hO[i] ? std::max<size_t>(1, static_cast<size_t>((static_cast<double>(hO[i]) / mxB) * 30.0)) : 0;
            const size_t lN = hN[i] ? std::max<size_t>(1, static_cast<size_t>((static_cast<double>(hN[i]) / mxB) * 30.0)) : 0;
            std::cout << "  " << p.muted() << std::left << std::setw(10) << lb.str() << " OB "
                      << p.text() << std::right << std::setw(3) << static_cast<int>(100.0 * static_cast<double>(hO[i]) / fc + 0.5) << "% "
                      << p.accent() << rep(p.blk(), lO) << p.reset() << "\n"
                      << "  " << std::string(10, ' ') << p.muted() << " NM "
                      << p.text() << std::right << std::setw(3) << static_cast<int>(100.0 * static_cast<double>(hN[i]) / fc + 0.5) << "% "
                      << p.base() << rep(p.blk(), lN) << p.reset() << "\n";
        }
        std::cout << "  " << p.muted() << "path: OB(+nowNs x3, symbol_, CallbackGuard/std::function) | NM(raw px,qty)" << p.reset() << "\n";
    }

    // ── WORKLOAD ─────────────────────────────────────────────────────────────
    section(p, "WORKLOAD");
    const long double notU = det.notional.toLD() / static_cast<long double>(c.scale);
    const double trPct = nEv > 0 ? (100.0 * static_cast<double>(det.trades) / nEv) : 0.0;
    std::cout << "  " << p.muted() << "trades " << p.text() << fmtNum(det.trades) << p.muted() << " (" << std::fixed << std::setprecision(1) << trPct << "%)"
              << " | vol " << p.text() << fmtCompact(det.vol)
              << p.muted() << " | notional " << p.text() << std::setprecision(2) << notU
              << p.muted() << " | vwap " << p.text() << (det.hasTr && det.vol ? fmtTicks(static_cast<Price>(det.notional.toLD() / det.vol), c.scale) : "N/A") << "\n"
              << "  " << p.muted() << "range " << p.text() << (det.hasTr ? (fmtTicks(det.minPx, c.scale) + ".." + fmtTicks(det.maxPx, c.scale)) : "N/A")
              << p.muted() << " | pool " << p.text() << fmtNum(fb->poolInUse()) << "/" << fmtNum(fb->poolCapacity())
              << p.muted() << " | rej " << p.text() << "add=" << det.addRej << " mod=" << det.modRej << " cncl=" << det.cnclFail << " oor=" << det.oor << p.reset() << "\n";

    auto mixCell = [&](const char* k, uint64_t cnt) {
        const double pc = nEv > 0 ? (100.0 * static_cast<double>(cnt) / nEv) : 0.0;
        const size_t bl = cnt ? std::max<size_t>(1, static_cast<size_t>((pc / 60.0) * 18.0)) : 0;
        std::ostringstream o;
        o << p.muted() << std::left << std::setw(4) << k << " " << p.text() << std::right << std::setw(4)
          << std::fixed << std::setprecision(1) << pc << "% " << p.accent() << rep(p.blk(), std::min<size_t>(bl, 18)) << p.reset()
          << std::string(18 - std::min<size_t>(bl, 18), ' ');
        return o.str();
    };
    std::cout << "  " << mixCell("LMT", det.lmt) << "  " << mixCell("MKT", det.mkt) << "\n"
              << "  " << mixCell("IOC", det.ioc) << "  " << mixCell("FOK", det.fok) << "\n"
              << "  " << mixCell("MOD", det.mod) << "  " << mixCell("CNCL", det.cncl) << "\n";

    // ── DEPTH ────────────────────────────────────────────────────────────────
    const auto asks = fb->topAsks(c.levels), bids = fb->topBids(c.levels);
    const auto sp = fb->spread();
    std::ostringstream dh;
    dh << "DEPTH  BBO " << (bids.empty() ? "N/A" : fmtTicks(bids[0].price, c.scale)) << " / " << (asks.empty() ? "N/A" : fmtTicks(asks[0].price, c.scale));
    if (sp.has_value() && !bids.empty() && !asks.empty()) {
        dh << " | mid " << std::fixed << std::setprecision(3)
           << (0.5L * (static_cast<long double>(bids[0].price) + static_cast<long double>(asks[0].price)) / static_cast<long double>(c.scale))
           << " | spread " << fmtTicks(*sp, c.scale) << " (" << *sp << "t)";
    } else dh << " | mid N/A | spread N/A";
    section(p, dh.str());
    if (bids.empty() && asks.empty()) {
        std::cout << p.muted() << "  (empty book)" << p.reset() << "\n\n";
    } else {
        Quantity mxQ = 1; for (const auto& l : asks) mxQ = std::max(mxQ, l.qty); for (const auto& l : bids) mxQ = std::max(mxQ, l.qty);
        std::vector<Quantity> aCum(asks.size(), 0); Quantity run = 0;
        for (size_t i = 0; i < asks.size(); ++i) { run += asks[i].qty; aCum[i] = run; }
        std::cout << p.muted() << "  " << std::left << std::setw(4) << "SIDE" << std::right << std::setw(10) << "PRICE" << std::setw(10) << "QTY" << std::setw(11) << "CUMQTY" << "  DEPTH" << p.reset() << "\n";
        for (int i = static_cast<int>(asks.size()) - 1; i >= 0; --i) {
            const auto& l = asks[static_cast<size_t>(i)];
            const size_t bl = std::max<size_t>(1, static_cast<size_t>((static_cast<double>(l.qty) / mxQ) * 24.0));
            std::cout << "  " << p.base() << std::left << std::setw(4) << "ASK" << p.text() << std::right << std::setw(10) << fmtTicks(l.price, c.scale)
                      << std::setw(10) << fmtNum(l.qty) << std::setw(11) << fmtNum(aCum[static_cast<size_t>(i)]) << "  " << p.base() << rep(p.blk(), bl) << p.reset() << "\n";
        }
        std::cout << "  " << p.rule() << rep(p.hl(), 14) << " spread "
                  << (sp.has_value() ? (fmtTicks(*sp, c.scale) + " (" + std::to_string(*sp) + "t)") : "N/A")
                  << " " << rep(p.hl(), 30) << p.reset() << "\n";
        run = 0;
        for (const auto& l : bids) {
            run += l.qty;
            const size_t bl = std::max<size_t>(1, static_cast<size_t>((static_cast<double>(l.qty) / mxQ) * 24.0));
            std::cout << "  " << p.accent() << std::left << std::setw(4) << "BID" << p.text() << std::right << std::setw(10) << fmtTicks(l.price, c.scale)
                      << std::setw(10) << fmtNum(l.qty) << std::setw(11) << fmtNum(run) << "  " << p.accent() << rep(p.blk(), bl) << p.reset() << "\n";
        }
        std::cout << "\n";
    }
    return (!diffOk || !inv.uncrossed || !inv.poolOk) ? 1 : 0;
}
