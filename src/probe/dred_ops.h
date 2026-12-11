// Naming the op a DRED report stops at, when the driver gives DRED no marker strings (AMD): DRED's auto-breadcrumbs
// number every recorded GPU operation of a command list from 0 at its Reset (SetMarker, BeginEvent, Draw*,
// ExecuteIndirect, Dispatch, ResourceBarrier, Clear*, Copy*, Resolve*, ...; state calls such as SetPipelineState are not
// breadcrumbs). A list of ours that puts a SetMarker before each op it wants named can then be read by marker ordinal:
// the report's running op follows the list's SetMarker #K (counted from 0), and the list's table, logged when it was
// recorded, says what follows marker #K. Pure, for tests/dred_ops_test.cpp.
#pragma once

#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace simqvfr::dred_ops {

// The last SetMarker at or before op `at` of a list's breadcrumb history: its ordinal among the list's markers (0: the
// list's first), its op number, and how many ops `at` lies after it. `found` false: no marker up to `at`.
struct MarkerPosition {
    bool found = false;
    uint32_t marker = 0;
    uint32_t op = 0;
    uint32_t after = 0;
};
inline MarkerPosition marker_before(const D3D12_AUTO_BREADCRUMB_OP* history, uint32_t count, uint32_t at) {
    MarkerPosition p;
    uint32_t markers = 0;
    for (uint32_t i = 0; history && i < count && i <= at; ++i)
        if (history[i] == D3D12_AUTO_BREADCRUMB_OP_SETMARKER) {
            p.found = true;
            p.marker = markers++;
            p.op = i;
        }
    if (p.found) p.after = at - p.op;
    return p;
}

// One op of a replayed list as its table names it: the ordinal of the SetMarker put right before it (kNoMarker: an op
// left out, no marker and no GPU op), and what it is ("DrawIndexed", "ExecuteIndirect sig 0x... DRAW_INDEXED",
// "DrawIndexed + sky split (2 draws)"). Runs of consecutive markers naming the same thing are written as one item.
inline constexpr uint32_t kNoMarker = UINT32_MAX;
struct Entry {
    uint32_t marker = kNoMarker;
    std::string what;
};

// The table's items, joined into lines of at most about `lineChars` characters, `maxLines` at most (the last says how
// many items it left out): "#12 ExecuteIndirect sig 0x1 DRAW_INDEXED", "#13-#51 DrawIndexed (39)", "(left out:
// ExecuteIndirect sig 0x2 DISPATCH)".
inline std::vector<std::string> table_lines(const std::vector<Entry>& entries, size_t lineChars, size_t maxLines) {
    std::vector<std::string> items;
    for (size_t i = 0; i < entries.size();) {
        const Entry& e = entries[i];
        size_t j = i + 1;
        if (e.marker != kNoMarker)
            while (j < entries.size() && entries[j].marker == entries[j - 1].marker + 1 && entries[j].what == e.what)
                ++j;
        char head[64];
        if (e.marker == kNoMarker)
            std::snprintf(head, sizeof(head), "(left out: ");
        else if (j - i == 1)
            std::snprintf(head, sizeof(head), "#%u ", e.marker);
        else
            std::snprintf(head, sizeof(head), "#%u-#%u ", e.marker, entries[j - 1].marker);
        std::string item = head + e.what;
        if (e.marker == kNoMarker)
            item += ")";
        else if (j - i > 1)
            item += " (" + std::to_string(j - i) + ")";
        items.push_back(std::move(item));
        i = j;
    }
    std::vector<std::string> lines;
    std::string line;
    size_t used = 0;
    for (; used < items.size(); ++used) {
        const std::string& item = items[used];
        if (!line.empty() && line.size() + 2 + item.size() > lineChars) {
            if (lines.size() + 1 >= maxLines) break;
            lines.push_back(line);
            line.clear();
        }
        line += (line.empty() ? "" : "; ") + item;
    }
    if (used < items.size()) line += "; ... " + std::to_string(items.size() - used) + " more items not logged";
    if (!line.empty()) lines.push_back(line);
    return lines;
}

}  // namespace simqvfr::dred_ops
