// Offline test of the mouse counts Reflex 2's Draw ahead lends the game (src/reflex2/lead_book.h), no game and no mouse. lead_book_test.exe; exit code 0 = passed.
#include "../src/reflex2/lead_book.h"

#include <cstdio>
#include <vector>

using namespace hsf::reflex2;

namespace {
int g_failed = 0;
void Check(bool ok, const char* what, double got) {
    std::printf("%s %s (%.3f)\n", ok ? "ok  " : "FAIL", what, got);
    if (!ok) ++g_failed;
}

// A mouse that reports every millisecond, a game that reads once a frame (or every report), and the empty reports once it rests.
struct Run {
    int64_t real = 0, game = 0, most = 0, wrong_way = 0;
    double early = 0.0;  // how far the game is ahead on average, in milliseconds of the mouse's speed
};
Run Play(const std::vector<int>& speed, const LeadRules& rules, int frame_ms) {
    Run r;
    LeadBook book;
    std::vector<int64_t> at{0};
    for (int v : speed) at.push_back(at.back() + v);
    int64_t sent = 0;
    int n = 0;
    for (size_t t = 12; t < at.size(); ++t) {
        const int64_t moved = at[t] - at[t - 12];
        if (t % frame_ms) continue;
        const int64_t report = at[t] - sent;
        sent = at[t];
        const int64_t before = book.Lent(), want = LeadTarget(rules, double(moved), 12.0, before);
        if (!report && want == before) continue;
        r.game += report + book.Take(want);
        r.most = std::max<int64_t>(r.most, std::llabs(book.Lent()));
        if (moved * book.Lent() < 0) ++r.wrong_way;
        if (moved) r.early += double(book.Lent()) / (double(moved) / 12.0), ++n;
    }
    r.real = at.back();
    if (n) r.early /= n;
    return r;
}
}  // namespace

int main() {
    LeadRules rules;
    rules.radians = 0.0007;  // 0.04 degrees a count
    rules.ahead_ms = 12.0;
    const std::vector<int> rest(60, 0);
    const auto join = [&](std::initializer_list<std::vector<int>> parts) {
        std::vector<int> all(20, 0);
        for (const auto& p : parts) all.insert(all.end(), p.begin(), p.end());
        all.insert(all.end(), rest.begin(), rest.end());
        return all;
    };
    for (int frame : {1, 8, 16}) {
        const Run pan = Play(join({std::vector<int>(300, 5)}), rules, frame);
        Check(pan.game == pan.real, "an even pan, then a stop: the game ends where the mouse is, to the count", double(pan.game - pan.real));
        Check(pan.most > 35 && pan.most < 50, "5 counts a millisecond, 12 ms to cover: about 42 counts ahead", double(pan.most));
        const Run back = Play(join({std::vector<int>(100, 7), std::vector<int>(100, -9), std::vector<int>(100, 3)}), rules, frame);
        Check(back.game == back.real, "two reversals: nothing is left over", double(back.game - back.real));
        Check(back.wrong_way == 0, "the lead never points against the mouse", double(back.wrong_way));
        std::vector<int> hand;
        for (int i = 0; i < 2000; ++i) hand.push_back(int(9 * std::sin(i * 0.011) + 5 * std::sin(i * 0.037 + 1)));
        const Run swing = Play(join({hand}), rules, frame);
        Check(swing.game == swing.real, "a hand that speeds up and slows down", double(swing.game - swing.real));
    }
    LeadRules fast = rules;
    const int64_t flick = LeadTarget(fast, 12 * 400.0, 12.0, 0);
    Check(std::fabs(double(flick) * fast.radians) <= LeadRules::kMost + 0.001, "a flick is led by 0.1 radians at most", double(flick) * fast.radians);
    Check(LeadTarget(rules, 0.0, 12.0, 40) == 0, "a mouse at rest has no lead", 0);
    Check(LeadTarget(rules, 60.0, 12.0, 40) == 40, "a small change of speed leaves the lead alone", 0);
    LeadRules none = rules;
    none.radians = 0.0;
    Check(LeadTarget(none, 100.0, 12.0, 0) == 0, "no lead without a known sensitivity", 0);
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
