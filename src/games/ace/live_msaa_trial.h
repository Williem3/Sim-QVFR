// [experiment] ace_live_msaa_trial (0 by default): a trial of live periphery under ACE's MSAA. With 1, while ACE's MSAA
// resolves run, the mod's MSAA hold and its "no DLSS seen" hold (MSAA runs without DLSS) don't apply; every other
// hold does. The picture may be wrong: ACE's resolves and AA history stay at the launch size. With 0 the inputs are
// left as they are. (recon: ace/multiview-msaa)
#pragma once

#include "games/ace/live_eyes.h"

namespace ace {

inline LiveEyesInputs live_msaa_trial(LiveEyesInputs in, bool trial) {
    if (!trial || !in.msaa) return in;
    in.msaa = false;
    in.dlssSeen = true;
    return in;
}

}  // namespace ace
