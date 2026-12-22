// The DLSS views module's state (state.h) and what every part uses: the tagged log line, giving up, compiling.
#include "../dlss_views.h"
#include "state.h"

#include <d3dcompiler.h>

#include <cstdarg>
#include <cstring>

#include "../../log.h"
#include "../d3d11_kit.h"

namespace simqvfr {
namespace dlss_views_impl {

State d;

const char* log_tag() { return d.cfg.tag ? d.cfg.tag : "dlss"; }

// A log line with the run's tag in front ("lmu dlss: ...").
void say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    log_tagged_v(log_tag(), format, args);
    va_end(args);
}

void give_up(const char* why) { give_up_once(d.off, log_tag(), why); }

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* profile, const D3D_SHADER_MACRO* macros) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), "dlss", macros, nullptr, entry, profile, 0, 0, &code, &errors))) {
        say("shader %s: %s", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

}  // namespace dlss_views_impl
}  // namespace simqvfr
