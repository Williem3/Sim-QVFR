// Offline check of which command signatures the focus replays leave out (games/ace/indirect_kind.h): compute work
// (DISPATCH, DISPATCH_RAYS) is, draws are not, whatever root arguments come before them.
#include "games/ace/indirect_kind.h"
#include "test_util.h"

namespace {

D3D12_INDIRECT_ARGUMENT_DESC arg(D3D12_INDIRECT_ARGUMENT_TYPE t) {
    D3D12_INDIRECT_ARGUMENT_DESC a{};
    a.Type = t;
    return a;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    using simqvfr::ace_indirect::runs_compute;
    const D3D12_INDIRECT_ARGUMENT_DESC dispatch[1] = {arg(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)};
    check(runs_compute(dispatch, 1), "DISPATCH alone (ACE's AMD legacy instance dispatch) is compute");

    const D3D12_INDIRECT_ARGUMENT_DESC constantsThenDispatch[2] = {arg(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT),
                                                                   arg(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)};
    check(runs_compute(constantsThenDispatch, 2), "root constants then DISPATCH is compute");

    const D3D12_INDIRECT_ARGUMENT_DESC rays[1] = {arg(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS)};
    check(runs_compute(rays, 1), "DISPATCH_RAYS is compute");

    const D3D12_INDIRECT_ARGUMENT_DESC drawIndexed[1] = {arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)};
    check(!runs_compute(drawIndexed, 1), "DRAW_INDEXED is a draw");

    const D3D12_INDIRECT_ARGUMENT_DESC drawWithViews[3] = {arg(D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW),
                                                           arg(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW),
                                                           arg(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)};
    check(!runs_compute(drawWithViews, 3), "vertex buffer and CBV changes then DRAW is a draw");

    const D3D12_INDIRECT_ARGUMENT_DESC mesh[1] = {arg(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)};
    check(!runs_compute(mesh, 1), "DISPATCH_MESH draws (graphics pipeline)");

    check(!runs_compute(nullptr, 3), "no argument descs: not compute");
    check(!runs_compute(dispatch, 0), "no arguments: not compute");
    return test_result();
}
