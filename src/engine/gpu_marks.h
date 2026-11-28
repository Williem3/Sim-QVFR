// GPU progress marks on D3D11 (development diagnostics): a D3D11.4 fence signalled on the immediate context at labelled
// points, and a watcher thread that logs where the GPU stopped when it stalls (the last mark it passed, the next ones it
// hadn't) or the device is removed. Thread-safe on the watcher's side (ID3D11Fence::GetCompletedValue); marks are
// issued from the thread that owns the immediate context. Off until armed: armed for a number of frames (a new size, the
// session's first frames), so the per-mark cost (a Signal, ~1 us) is paid only where a hang is looked for.
// 2026-11-28: ACC at 300% focus density stopped the GPU for 12-30 s at its first composed frames (device removed); no
// CPU stack shows which GPU work.
#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace simqvfr::gpu_marks {

// The fence and the watcher on `device` (D3D11.4: Windows 10 1703+); `tag` prefixes the log lines. False: unavailable.
bool start(ID3D11Device* device, const char* tag);
void stop();
// Marks are issued for the next `frames` frames (frame_end counts them down); 0 disarms.
void arm(unsigned frames);
bool armed();
// A mark on `context` (the immediate context) after the work issued so far: `label` a string literal, `detail` a number
// (a draw index, a size). Nothing when not armed.
void mark(ID3D11DeviceContext* context, const char* label, uint64_t detail = 0);
// A frame's end: counts the armed frames down and marks it.
void frame_end(ID3D11DeviceContext* context, uint64_t frame);
// Tests: marks issued, and the last the GPU passed.
uint64_t issued_count();
uint64_t completed_count();

}  // namespace simqvfr::gpu_marks
