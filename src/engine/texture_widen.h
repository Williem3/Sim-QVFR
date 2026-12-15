// Texture widening (SqvfrHost::texture_widen, a mod's opt-in; off unless a rule is set): the game's textures of one exact
// size, multisampled and bound as render targets or depth, are created wider (and taller) than asked at
// ID3D11Device::CreateTexture2D / ID3D11Device3::CreateTexture2D1 on the devices the multi-view shader service hooked
// (multi_view_shaders.cpp adds those two entries to a device's vtable copy only once a rule is first set). The game
// draws and reads them as it would the asked size (its viewports, its Load at integer pixels); the extra room is for a
// mod to draw into. Everything else, and every texture the core or a mod makes itself, is created as asked.
//
// A widened texture carries a private-data record (kWidenedGuid: the asked and real sizes; no reference held), so
// texture_widened answers for it while it lives. With reportAskedDesc, its GetDesc (ID3D11Texture2D, vtable entry 10) and
// GetDesc1 (ID3D11Texture2D1, 11) answer the asked size: the object points at a copy of its class's vtable with those two
// entries replaced (object_vtable.h; one copy per class, shared by every widened texture, nothing per object). And at
// the rule's first widened creation d3d11's own GetDesc / GetDesc1 FUNCTIONS are hooked too (texture_widen.cpp, for the
// process's life; only ever for a rule with reportAskedDesc): a caller that reaches the function past the texture's
// vtable (a cached pointer to it, another hooker's thunk) gets the asked size as well, and each such caller is logged
// once. IDXGISurface::GetDesc answers the asked size too (DXGI asks the texture's own GetDesc: WARP, 2026-12-06); D3D11's
// own views, clears, copies and resolves use the real size (texture_widen_test, texture_widen_getdesc_test). The core's
// own code that reads a game texture's size calls real_texture_desc (texture_widen_record.h: the record's real size put
// over whatever GetDesc answered).
#pragma once

#include <d3d11_3.h>

#include <cstdint>
#include <string>

#include "texture_widen_record.h"  // the record, real_texture_desc

namespace simqvfr::widen {

struct Rule {
    uint32_t minSamples = 2;     // the sample count at least
    uint32_t width = 0, height = 0;  // the exact size asked; 0, 0: the size last offered (note_offered)
    uint32_t bindAny = 0;        // D3D11_BIND_* bits, any of them (0xFFFFFFFF: any bind flags at all; 0 widens nothing)
    uint32_t extraWidth = 0, extraHeight = 0;
    bool reportAskedDesc = false;
};

// What a creation's desc is to the rule (pure: the tests run it alone). `offeredW` x `offeredH` stand for a rule's 0, 0.
struct Desc {
    uint32_t width = 0, height = 0, mipLevels = 1, arraySize = 1, samples = 1, bind = 0;
};
bool matches(const Rule& rule, const Desc& desc, uint32_t offeredW, uint32_t offeredH);
// The real size for a match (false: past D3D11's 16384, or no size known).
bool widened_size(const Rule& rule, const Desc& desc, uint32_t& width, uint32_t& height);

// Sets the rule (null clears it; creations from then on as asked). False with `why` when it can't be honoured (the
// multi-view shader service not installed, or SQVFR_MVS_KEEP_DEVICE_HOOKS off: the device the game makes after its first
// session wouldn't be seen; a rule that widens nothing). Logs either way.
bool set_rule(const Rule* rule, std::string* why = nullptr);
bool active();  // a rule is set (one atomic load: the creation entries' fast path)
// The eye size the layer offered the game (xrEnumerateViewConfigurationViews), for a rule of 0, 0.
void note_offered(uint32_t width, uint32_t height);
void offered(uint32_t& width, uint32_t& height);  // that size (0, 0 before the game asked)

// A creation through a hooked device's entry (multi_view_shaders.cpp), the rule active: `original` the device's own
// entry, `caller` the creating call's return address (the core's own and a mod's creations pass as asked).
using Create2DFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*,
                                               ID3D11Texture2D**);
using Create2D1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device3*, const D3D11_TEXTURE2D_DESC1*,
                                                const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D1**);
HRESULT create_2d(ID3D11Device* device, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init,
                  ID3D11Texture2D** out, Create2DFn original, const void* caller);
HRESULT create_2d1(ID3D11Device3* device, const D3D11_TEXTURE2D_DESC1* desc, const D3D11_SUBRESOURCE_DATA* init,
                   ID3D11Texture2D1** out, Create2D1Fn original, const void* caller);

// A mod DLL's module: its creations pass as asked (the mod loader registers each mod it loads). The core's own module
// (sim-qvfr.dll) passes too; where the core is linked into the exe (the tests) it doesn't, and OwnScope marks its own.
void own_module(void* module);  // an HMODULE
// The core's own creations on this thread while it lives: passed as asked, whichever module calls.
struct OwnScope {
    OwnScope();
    ~OwnScope();
    OwnScope(const OwnScope&) = delete;
    OwnScope& operator=(const OwnScope&) = delete;
};

struct Widened {
    uint32_t askedWidth = 0, askedHeight = 0, width = 0, height = 0, format = 0, samples = 0;
};
// The record of a texture the rule widened (any interface of a D3D11 texture: its device child's private data). False:
// not widened (or not a texture).
bool widened(void* texture, Widened& out);

// The GetDesc function hooks (reportAskedDesc): 0 not asked yet (no widened creation with the option), 1 in, 2 refused
// (logged). Calls on a widened texture that reached d3d11's GetDesc / GetDesc1 through the texture's own vtable entry
// (the class copy), past it (a cached pointer, another hooker's thunk: answered by the function hook), and of the latter
// those whose immediate caller is d3d11.dll's or dxgi.dll's own code.
int getdesc_hook_state();
uint64_t getdesc_through_vtable();
uint64_t getdesc_past_vtable();
uint64_t getdesc_from_runtime();
// The tests: a hooked function's address (0..2 GetDesc's, 3..5 GetDesc1's; null: none or not hooked), and the function
// hooks allowed or not (off: the next widened creation with reportAskedDesc refuses them, the class copies alone answer;
// on again: asked again at the next one).
void* getdesc_function(int which);
void allow_function_hook(bool on);

uint64_t textures_widened();  // since the process started
// When the rule first matched a creation it saw (QueryPerformanceCounter ticks; 0: none yet), widened or not.
int64_t first_match_qpc();
uint64_t extra_bytes();       // their extra memory (by the format's size; formats not known count 0)
uint32_t format_bits(uint32_t dxgiFormat);  // bits per texel of a DXGI format (0: not known)

}  // namespace simqvfr::widen
