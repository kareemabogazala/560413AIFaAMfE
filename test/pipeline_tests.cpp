// Correctness tests for rules, matching, priority and the pipeline walk.
//
// Every case here is hand-checkable: the functions are scale/offset, so the
// expected output of a walk can be computed on paper.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "function_table.h"
#include "pipeline.h"
#include "registry.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const std::string& what) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("FAIL %s\n", what.c_str());
    }
}

void CheckEq(std::uint64_t got, std::uint64_t want, const std::string& what) {
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s: got %llu, want %llu\n", what.c_str(),
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

void CheckStatus(ft::WalkStatus got, ft::WalkStatus want, const std::string& what) {
    ++g_checks;
    if (got != want) {
        ++g_failures;
        std::printf("FAIL %s: got %s, want %s\n", what.c_str(), ft::ToString(got),
                    ft::ToString(want));
    }
}

// Adds a function of the given kind and returns its cookie.
ft::Cookie AddFn(const ft::Registry& registry, ft::FunctionTable* table,
                 const std::string& kind, const std::string& key,
                 const std::string& value, const std::string& name) {
    ft::FunctionSpec spec;
    spec.kind = kind;
    spec.name = name;
    if (!key.empty()) spec.params.Set(key, value);
    std::string error;
    const ft::Cookie c = registry.Instantiate(spec, table, &error);
    Check(c != ft::kNoCookie, "add " + name + ": " + error);
    return c;
}

ft::Rule MakeRule(std::uint32_t prio, std::uint64_t match, std::uint64_t mask,
                  ft::Cookie cookie) {
    ft::Rule r;
    r.priority = prio;
    r.match = match;
    r.mask = mask;
    r.cookie = cookie;
    r.action = ft::Action::Output;
    return r;
}

// --- the cases --------------------------------------------------------------

void TestMatching() {
    ft::Rule exact = MakeRule(0, 42, ~std::uint64_t{0}, 1);
    Check(exact.Matches(42), "exact rule matches its value");
    Check(!exact.Matches(43), "exact rule rejects another value");

    ft::Rule wildcard = MakeRule(0, 0, 0, 1);
    Check(wildcard.Matches(0), "wildcard matches zero");
    Check(wildcard.Matches(123456789), "wildcard matches anything");

    // Match on the low bit only: even versus odd.
    ft::Rule even = MakeRule(0, 0x0, 0x1, 1);
    Check(even.Matches(4) && even.Matches(100), "low-bit rule matches even");
    Check(!even.Matches(5) && !even.Matches(101), "low-bit rule rejects odd");

    // Match on the top byte only, which the value's low bits cannot affect.
    ft::Rule top = MakeRule(0, 0xAB00000000000000ull, 0xFF00000000000000ull, 1);
    Check(top.Matches(0xAB00000000000000ull), "top-byte rule matches");
    Check(top.Matches(0xABCDEF0123456789ull), "top-byte rule ignores low bits");
    Check(!top.Matches(0xAC00000000000000ull), "top-byte rule rejects other byte");
}

void TestPriorityAndTieBreak() {
    ft::FlowTable table(0);
    const ft::RuleId low = table.AddRule(MakeRule(10, 0, 0, 1));    // wildcard
    const ft::RuleId high = table.AddRule(MakeRule(100, 4, 0xFF, 2));  // exact-ish

    Check(table.Size() == 2, "table holds both rules");
    const ft::Rule* hit = table.Lookup(4);
    Check(hit != nullptr && hit->id == high, "higher priority wins when both match");
    const ft::Rule* other = table.Lookup(5);
    Check(other != nullptr && other->id == low, "falls back to the wildcard");

    // Equal priority, both matching: the rule added first wins, so a walk is
    // reproducible rather than arbitrary.
    ft::FlowTable tie(1);
    const ft::RuleId first = tie.AddRule(MakeRule(50, 0, 0, 1));
    tie.AddRule(MakeRule(50, 0, 0, 2));
    const ft::Rule* tie_hit = tie.Lookup(7);
    Check(tie_hit != nullptr && tie_hit->id == first, "equal priority: older wins");

    // Removing the winner exposes the next rule.
    Check(table.RemoveRule(high), "remove the high-priority rule");
    const ft::Rule* after = table.Lookup(4);
    Check(after != nullptr && after->id == low, "lookup falls through after remove");
    Check(!table.RemoveRule(high), "removing a gone rule reports false");
}

void TestWalkChain() {
    const ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable functions;
    ft::Pipeline pipeline;

    const ft::Cookie triple = AddFn(registry, &functions, "scale", "factor", "3", "triple");
    const ft::Cookie plus100 = AddFn(registry, &functions, "offset", "delta", "100", "plus100");
    const ft::Cookie twice = AddFn(registry, &functions, "scale", "factor", "2", "twice");

    // table 0: even -> triple -> table 1 ; odd -> +100 -> table 1
    ft::Rule even = MakeRule(100, 0x0, 0x1, triple);
    even.action = ft::Action::Goto;
    even.next_table = 1;
    pipeline.EnsureTable(0).AddRule(even);

    ft::Rule odd = MakeRule(100, 0x1, 0x1, plus100);
    odd.action = ft::Action::Goto;
    odd.next_table = 1;
    pipeline.EnsureTable(0).AddRule(odd);

    // table 1: everything doubles and outputs
    pipeline.EnsureTable(1).AddRule(MakeRule(0, 0, 0, twice));

    Check(pipeline.TableCount() == 2, "two tables");
    Check(pipeline.RuleCount() == 3, "three rules");

    // 4 is even: 4*3 = 12, then 12*2 = 24.
    const ft::Walk a = pipeline.Run(functions, 4);
    CheckStatus(a.status, ft::WalkStatus::Ok, "even walk succeeds");
    CheckEq(a.output, 24, "even walk output");
    Check(a.path.size() == 2, "even walk took two hops");
    if (a.path.size() == 2) {
        CheckEq(a.path[0].input, 4, "hop 0 input");
        CheckEq(a.path[0].output, 12, "hop 0 output");
        Check(a.path[0].table == 0 && a.path[0].has_next && a.path[0].next_table == 1,
              "hop 0 gotos table 1");
        CheckEq(a.path[1].input, 12, "hop 1 input: the previous output");
        CheckEq(a.path[1].output, 24, "hop 1 output");
        Check(a.path[1].table == 1 && !a.path[1].has_next, "hop 1 outputs");
    }

    // 5 is odd: 5+100 = 105, then 105*2 = 210.
    const ft::Walk b = pipeline.Run(functions, 5);
    CheckStatus(b.status, ft::WalkStatus::Ok, "odd walk succeeds");
    CheckEq(b.output, 210, "odd walk output");

    // Starting in table 1 skips the split: 7*2 = 14, one hop.
    const ft::Walk c = pipeline.Run(functions, 7, 1);
    CheckStatus(c.status, ft::WalkStatus::Ok, "walk from table 1 succeeds");
    CheckEq(c.output, 14, "walk from table 1 output");
    Check(c.path.size() == 1, "walk from table 1 took one hop");
}

void TestFailureModes() {
    const ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable functions;
    ft::Pipeline pipeline;
    const ft::Cookie twice = AddFn(registry, &functions, "scale", "factor", "2", "twice");

    // No such table: nothing was ever created.
    const ft::Walk missing = pipeline.Run(functions, 1, 9);
    CheckStatus(missing.status, ft::WalkStatus::NoSuchTable, "walk into a missing table");
    Check(missing.path.empty(), "failed walk has no hops");
    Check(missing.stopped_at == 9, "failure records the table");

    // Table miss: the table exists but only matches 4.
    pipeline.EnsureTable(0).AddRule(MakeRule(10, 4, 0xFF, twice));
    CheckStatus(pipeline.Run(functions, 5).status, ft::WalkStatus::TableMiss,
                "unmatched input is a table miss");
    CheckStatus(pipeline.Run(functions, 4).status, ft::WalkStatus::Ok,
                "matched input still works");

    // Goto a table that does not exist.
    ft::Rule dangling = MakeRule(20, 0, 0, twice);
    dangling.action = ft::Action::Goto;
    dangling.next_table = 77;
    pipeline.EnsureTable(0).AddRule(dangling);
    const ft::Walk dang = pipeline.Run(functions, 5);
    CheckStatus(dang.status, ft::WalkStatus::NoSuchTable, "goto a missing table");
    Check(dang.path.size() == 1, "the hop before the dangling goto is recorded");

    // The rule's function is deleted out from under it.
    Check(functions.Remove(twice), "remove the function a rule points at");
    CheckStatus(pipeline.Run(functions, 4).status, ft::WalkStatus::FunctionFailed,
                "a rule pointing at a deleted function fails");
}

void TestHopCap() {
    const ft::Registry registry = ft::BuiltinRegistry();
    ft::FunctionTable functions;
    ft::Pipeline pipeline;
    const ft::Cookie id = AddFn(registry, &functions, "identity", "", "", "passthrough");

    // A table whose wildcard rule gotos itself: an infinite loop without the cap.
    ft::Rule loop = MakeRule(0, 0, 0, id);
    loop.action = ft::Action::Goto;
    loop.next_table = 0;
    pipeline.EnsureTable(0).AddRule(loop);

    const ft::Walk w = pipeline.Run(functions, 9);
    CheckStatus(w.status, ft::WalkStatus::MaxHopsExceeded, "self-goto trips the cap");
    Check(w.path.size() == ft::Pipeline::kMaxHops, "the walk stops at exactly kMaxHops");
    Check(ft::Pipeline::kMaxHops == 32, "the cap is 32");

    // A two-table cycle is caught the same way.
    ft::Pipeline two;
    ft::Rule to1 = MakeRule(0, 0, 0, id);
    to1.action = ft::Action::Goto;
    to1.next_table = 1;
    two.EnsureTable(0).AddRule(to1);
    ft::Rule to0 = MakeRule(0, 0, 0, id);
    to0.action = ft::Action::Goto;
    to0.next_table = 0;
    two.EnsureTable(1).AddRule(to0);
    CheckStatus(two.Run(functions, 3).status, ft::WalkStatus::MaxHopsExceeded,
                "a two-table cycle trips the cap");

    // A chain exactly one hop under the cap must still complete.
    ft::Pipeline chain;
    const std::size_t depth = ft::Pipeline::kMaxHops;
    for (std::size_t i = 0; i < depth; ++i) {
        ft::Rule r = MakeRule(0, 0, 0, id);
        if (i + 1 < depth) {
            r.action = ft::Action::Goto;
            r.next_table = static_cast<ft::TableId>(i + 1);
        }
        chain.EnsureTable(static_cast<ft::TableId>(i)).AddRule(r);
    }
    const ft::Walk deep = chain.Run(functions, 11);
    CheckStatus(deep.status, ft::WalkStatus::Ok, "a chain of exactly kMaxHops completes");
    CheckEq(deep.output, 11, "identity chain returns its input");
    Check(deep.path.size() == depth, "the deep chain used every hop");
}

void TestRuleParsing() {
    ft::RuleSpec spec;
    std::string error;

    Check(ft::ParseRuleLine("table=2 prio=100 match=0x10 mask=0xf0 fn=triple goto=3",
                            &spec, &error),
          "parse a full rule: " + error);
    CheckEq(spec.table, 2, "parsed table");
    CheckEq(spec.priority, 100, "parsed priority");
    CheckEq(spec.match, 0x10, "parsed hex match");
    CheckEq(spec.mask, 0xf0, "parsed hex mask");
    Check(spec.function_name == "triple", "parsed function name");
    Check(spec.has_goto && spec.next_table == 3, "parsed goto");

    // A match with no mask is an exact match.
    Check(ft::ParseRuleLine("fn=cube match=42", &spec, &error), "parse match without mask");
    CheckEq(spec.mask, ~std::uint64_t{0}, "a bare match becomes an exact match");
    Check(!spec.has_goto, "no goto means output");

    // A mask of zero stays a wildcard.
    Check(ft::ParseRuleLine("fn=cube mask=0", &spec, &error), "parse a wildcard");
    CheckEq(spec.mask, 0, "mask=0 stays a wildcard");

    // Rejections.
    Check(!ft::ParseRuleLine("table=0 prio=1", &spec, &error), "a row without fn is rejected");
    Check(!ft::ParseRuleLine("fn=triple prio=abc", &spec, &error), "a bad number is rejected");
    Check(!ft::ParseRuleLine("fn=triple nosuchkey=1", &spec, &error), "an unknown key is rejected");
    Check(!ft::ParseRuleLine("fn=triple bare", &spec, &error), "a bare token is rejected");
    Check(!ft::ParseRuleLine("   ", &spec, &error), "an empty row is rejected");
}

void TestNumberParsing() {
    std::uint64_t v = 0;
    Check(ft::ParseNumber("0", &v) && v == 0, "parse 0");
    Check(ft::ParseNumber("42", &v) && v == 42, "parse decimal");
    Check(ft::ParseNumber("0xff", &v) && v == 255, "parse lowercase hex");
    Check(ft::ParseNumber("0XFF", &v) && v == 255, "parse uppercase hex");
    Check(ft::ParseNumber("18446744073709551615", &v) && v == ~std::uint64_t{0},
          "parse the largest 64-bit value");
    Check(!ft::ParseNumber("", &v), "reject empty");
    Check(!ft::ParseNumber("12ab", &v), "reject decimal with letters");
    Check(!ft::ParseNumber("0x", &v), "reject a bare 0x");
    Check(!ft::ParseNumber("-5", &v), "reject negative");
}

}  // namespace

int main() {
    TestNumberParsing();
    TestMatching();
    TestPriorityAndTieBreak();
    TestWalkChain();
    TestFailureModes();
    TestHopCap();
    TestRuleParsing();

    std::printf("\npipeline tests: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
