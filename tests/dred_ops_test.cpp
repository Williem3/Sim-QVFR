// Offline check of the DRED op naming (probe/dred_ops.h): the running op's place after the list's SetMarkers, as a DRED
// report reads it, and a focus replay's op table, as "ace amd diag: replay ops of" logs it.
#include "probe/dred_ops.h"
#include "test_util.h"

namespace {

using simqvfr::dred_ops::Entry;
using simqvfr::dred_ops::kNoMarker;
using simqvfr::dred_ops::marker_before;
using simqvfr::dred_ops::table_lines;

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // A focus replay as recorded: our step marker, ACE's list name, a constants Dispatch, a barrier, then a marker
    // before each of ACE's ops.
    const D3D12_AUTO_BREADCRUMB_OP history[] = {
        D3D12_AUTO_BREADCRUMB_OP_SETMARKER,             // 0: marker #0 (the step)
        D3D12_AUTO_BREADCRUMB_OP_SETMARKER,             // 1: marker #1 (ACE's list name)
        D3D12_AUTO_BREADCRUMB_OP_DISPATCH,              // 2: our constants copy
        D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER,       // 3
        D3D12_AUTO_BREADCRUMB_OP_SETMARKER,             // 4: marker #2
        D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED,  // 5
        D3D12_AUTO_BREADCRUMB_OP_SETMARKER,             // 6: marker #3
        D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT,       // 7
        D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER,       // 8
    };
    auto p = marker_before(history, 9, 7);
    check(p.found && p.marker == 3 && p.op == 6 && p.after == 1, "the ExecuteIndirect at op 7 is 1 op after marker #3");
    p = marker_before(history, 9, 6);
    check(p.found && p.marker == 3 && p.op == 6 && p.after == 0, "a running SetMarker is its own marker, 0 ops after");
    p = marker_before(history, 9, 3);
    check(p.found && p.marker == 1 && p.after == 2, "the barrier at op 3 is 2 ops after marker #1");
    const D3D12_AUTO_BREADCRUMB_OP none[] = {D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED, D3D12_AUTO_BREADCRUMB_OP_DISPATCH};
    check(!marker_before(none, 2, 1).found, "no marker before the op: not found");
    check(!marker_before(nullptr, 0, 0).found, "no history: not found");
    p = marker_before(history, 3, 8);
    check(p.found && p.marker == 1 && p.op == 1, "an op past the history's count reads only what the history has");

    // The table: runs of one op kind on consecutive markers merge; a left-out op keeps its place without a marker.
    std::vector<Entry> table;
    table.push_back({2, "DrawIndexedInstanced"});
    table.push_back({3, "DrawIndexedInstanced"});
    table.push_back({4, "DrawIndexedInstanced"});
    table.push_back({kNoMarker, "ExecuteIndirect sig 0x1 DISPATCH"});
    table.push_back({5, "ExecuteIndirect sig 0x2 DRAW_INDEXED"});
    table.push_back({6, "DrawIndexedInstanced"});
    std::vector<std::string> lines = table_lines(table, 900, 8);
    check(lines.size() == 1, "a short table is one line");
    check(!lines.empty() && lines[0] ==
                                "#2-#4 DrawIndexedInstanced (3); (left out: ExecuteIndirect sig 0x1 DISPATCH); #5 "
                                "ExecuteIndirect sig 0x2 DRAW_INDEXED; #6 DrawIndexedInstanced",
          "runs merged, the left-out op in its place, single ops by their marker");

    std::vector<Entry> two = {{7, "DrawInstanced"}, {9, "DrawInstanced"}};
    lines = table_lines(two, 900, 8);
    check(lines.size() == 1 && lines[0] == "#7 DrawInstanced; #9 DrawInstanced", "markers not consecutive: not merged");

    // Long tables wrap, and past maxLines say how much they left out.
    std::vector<Entry> alternating;
    for (uint32_t m = 0; m < 400; ++m)
        alternating.push_back({m, m % 2 ? "DrawIndexedInstanced" : "ExecuteIndirect sig 0x3 DRAW_INDEXED"});
    lines = table_lines(alternating, 200, 4);
    check(lines.size() == 4, "a long table stops at maxLines");
    bool short_enough = true;
    for (size_t i = 0; i + 1 < lines.size(); ++i) short_enough = short_enough && lines[i].size() <= 200;
    check(short_enough, "every full line stays within lineChars");
    check(!lines.empty() && lines.back().find("more items not logged") != std::string::npos,
          "the last line says how many items were left out");
    check(table_lines({}, 900, 8).empty(), "an empty table: no lines");
    return test_result();
}
