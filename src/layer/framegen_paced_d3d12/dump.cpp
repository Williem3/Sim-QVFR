// framegen_paced_dump: one frame's picture inputs into the log folder. See dump.h.
#include "layer/framegen_paced_d3d12/dump.h"

#include <windows.h>

#include <cstdio>
#include <fstream>

#include "engine/periphery_mip.h"
#include "log.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

namespace {

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

void append(std::string& to, const char* name, const float* v, int n) {
    char t[64];
    to += name;
    for (int i = 0; i < n; ++i) {
        std::snprintf(t, sizeof(t), " %.9g", v[i]);
        to += t;
    }
    to += "\n";
}

void describe(std::string& to, const std::string& view, const warp12::ViewSource& v) {
    char t[160];
    std::snprintf(t, sizeof(t), "%s size %u %u\n%s headInVectors %d\n", view.c_str(), v.w, v.h, view.c_str(),
                  v.headInVectors ? 1 : 0);
    to += t;
    append(to, (view + " unit").c_str(), v.unit, 2);
    append(to, (view + " depthTerms").c_str(), v.depthTerms, 2);
    append(to, (view + " jitter").c_str(), v.jitter, 2);
    append(to, (view + " tan").c_str(), v.tan, 4);
    append(to, (view + " prevTan").c_str(), v.prevTan, 4);
    append(to, (view + " turn").c_str(), v.turn, 9);
    append(to, (view + " prevTurn").c_str(), v.prevTurn, 9);
}

// An address in this module, for the writer's module reference.
void writer_entry() {}

}  // namespace

bool Dump::add(ID3D12Device* device, ID3D12GraphicsCommandList* list, const char* name, ID3D12Resource* from,
               D3D12_RESOURCE_STATES rest, uint32_t slice, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!from) return true;
    const D3D12_RESOURCE_DESC d = from->GetDesc();
    Item item;
    item.name = name;
    D3D12_RESOURCE_DESC region = d;
    region.Width = w;
    region.Height = h;
    region.DepthOrArraySize = region.MipLevels = 1;
    device->GetCopyableFootprints(&region, 0, 1, 0, &item.footprint, &item.rows, &item.rowBytes, nullptr);
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (UINT64)item.footprint.Footprint.RowPitch * item.rows;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&item.buffer))))
        return false;
    const bool move = (rest & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    if (move) {
        const D3D12_RESOURCE_BARRIER b = transition(from, rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst{item.buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        src{from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.PlacedFootprint = item.footprint;
    src.SubresourceIndex = slice * d.MipLevels;
    const D3D12_BOX box{x, y, 0, x + w, y + h, 1};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    if (move) {
        const D3D12_RESOURCE_BARRIER b = transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
        list->ResourceBarrier(1, &b);
    }
    char t[160];
    std::snprintf(t, sizeof(t), "file %s.bin: %u x %u, format %d, %llu bytes a row\n", name, w, h, (int)d.Format,
                  (unsigned long long)item.rowBytes);
    text_ += t;
    items_.push_back(std::move(item));
    return true;
}

bool Dump::record(ID3D12Device* device, ID3D12GraphicsCommandList* list, const FramePicture& p, uint64_t frame) {
    if (recorded_ || !device || !list) return false;
    recorded_ = true;
    frame_ = frame;
    {  // ([experiment] ace_object_motion: the same frame's blocks and rows beside the dump, for the object-box script)
        char t[200];
        uint32_t counter = 0;
        const uint32_t taken = mv12::object_motion_dump(frame, p.mvFrame, &counter);
        std::snprintf(t, sizeof(t), "multiview frame %u\nmultiview frame source %s (the core's counter %u)\n", taken,
                      p.mvFrame ? "the picture's ring entry" : "the core's counter (the picture holds copies)",
                      counter);
        text_ += t;
    }
    bool ok = true;
    for (int e = 0; e < 2; ++e) {
        const warp12::EyeSource& s = p.eye[e];
        if (p.eyeUse[e] < 0) continue;
        const std::string eye = "eye" + std::to_string(e);
        char t[200];
        std::snprintf(t, sizeof(t), "%s at %u %u slice %u size %u %u feather %.9g time %lld before %lld focus %d\n",
                      eye.c_str(), s.x, s.y, s.slice, s.w, s.h, s.feather, (long long)s.time, (long long)s.beforeTime,
                      s.hasFocus ? 1 : 0);
        text_ += t;
        append(text_, (eye + " tan").c_str(), s.tan, 4);
        append(text_, (eye + " pose").c_str(), s.pose.q, 4);
        append(text_, (eye + " position").c_str(), s.pose.p, 3);
        append(text_, (eye + " before pose").c_str(), s.before.q, 4);
        append(text_, (eye + " before position").c_str(), s.before.p, 3);
        describe(text_, eye + " outer", s.outer);
        ok &= add(device, list, (eye + "_colour").c_str(), s.colour, s.colourState, s.slice, s.x, s.y, s.w, s.h);
        ok &= add(device, list, (eye + "_outer_vectors").c_str(), s.outer.motion, s.outer.motionState, 0, 0, 0,
                  s.outer.w, s.outer.h);
        ok &= add(device, list, (eye + "_outer_depth").c_str(), s.outer.depth, s.outer.depthState, 0, 0, 0, s.outer.w,
                  s.outer.h);
        ok &= add(device, list, (eye + "_outer_reactive").c_str(), s.outer.reactive, s.outer.reactiveState, 0, 0, 0,
                  s.outer.w, s.outer.h);
        if (!s.hasFocus) continue;
        describe(text_, eye + " focus", s.focus);
        ok &= add(device, list, (eye + "_focus_vectors").c_str(), s.focus.motion, s.focus.motionState, 0, 0, 0,
                  s.focus.w, s.focus.h);
        ok &= add(device, list, (eye + "_focus_depth").c_str(), s.focus.depth, s.focus.depthState, 0, 0, 0, s.focus.w,
                  s.focus.h);
    }
    if (!ok) {
        items_.clear();
        written_ = true;
        finished_ = true;
        logf("framegen paced d3d12: dump: game frame %llu's inputs not copied (a read-back buffer not made)",
             (unsigned long long)frame);
    }
    return ok;
}

Dump::~Dump() {
    if (writer_.joinable()) writer_.join();
}

void Dump::submitted(uint64_t value) {
    if (!recorded_ || written_ || value_ != UINT64_MAX) return;
    if (value) {
        value_ = value;
        return;
    }
    written_ = true;  // the buffers were never filled: never written
    finished_ = true;
    items_.clear();
    logf("framegen paced d3d12: dump: game frame %llu's copies were not sent: nothing written",
         (unsigned long long)frame_);
}

bool Dump::write_when_done(uint64_t done) {
    if (written_) return true;
    if (!recorded_ || value_ == UINT64_MAX || done < value_) return false;
    written_ = true;
    // (the writer holds a reference on our module until its very last instruction: a dump kept past the session's end
    // may outlive the layer's FreeLibrary, and its code mustn't be unmapped under it. FreeLibraryAndExitThread drops the
    // reference and ends the thread in one call, after which nothing of ours runs on it; DLL_THREAD_DETACH still
    // cleans the CRT's per-thread data, and a join of the std::thread waits for that exit as for a return.)
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&writer_entry), &self))
        self = nullptr;
    writer_ = std::thread([this, self] {
        write();  // (the last use of `this`: the dump may be let go once finished_ is set)
        if (self) FreeLibraryAndExitThread(self, 0);
    });
    return true;
}

void Dump::write() {
    const std::wstring folder = log_directory() + L"\\framegen-paced-dump-" + std::to_wstring(frame_);
    CreateDirectoryW(folder.c_str(), nullptr);
    bool ok = true;
    for (Item& item : items_) {
        void* data = nullptr;
        const D3D12_RANGE all{0, (SIZE_T)item.footprint.Footprint.RowPitch * item.rows};
        if (FAILED(item.buffer->Map(0, &all, &data))) {
            ok = false;
            continue;
        }
        std::ofstream out(folder + L"\\" + std::wstring(item.name.begin(), item.name.end()) + L".bin",
                          std::ios::binary);
        for (uint32_t r = 0; r < item.rows; ++r)
            out.write(static_cast<const char*>(data) + (size_t)r * item.footprint.Footprint.RowPitch,
                      (std::streamsize)item.rowBytes);
        ok &= out.good();
        const D3D12_RANGE none{0, 0};
        item.buffer->Unmap(0, &none);
    }
    std::ofstream(folder + L"\\inputs.txt", std::ios::binary) << text_;
    logf("framegen paced d3d12: dump: game frame %llu's inputs written (%zu files%s) to %ls",
         (unsigned long long)frame_, items_.size(), ok ? "" : ", some failed", folder.c_str());
    items_.clear();
    finished_ = true;
}

}  // namespace simqvfr::layer::framegen_paced_d3d12
