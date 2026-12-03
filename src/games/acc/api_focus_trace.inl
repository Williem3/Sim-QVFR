// The settings resilience trace's side in api_focus.cpp (api_focus_trace.h), included at the end of api_focus.cpp inside
// namespace acc: it reads that file's state (the eyes, the twins, the frame's counters) and writes nothing of it but the
// two extra gate frames of a capture (extraGates) and the fixes in effect (fixSceneAny, fixToneAny: the A/B's flips).
namespace focus_trace {

bool on = false;

namespace {

namespace st = settings_trace;
namespace pcl = pass_classify;

bool wantedOn = false;     // [experiment] acc_settings_trace (configure: once a process; every session's start reads it)
bool stepsWanted = false;  // [experiment] acc_settings_steps
st::Files files;
bool filesForTest = false;
std::wstring stepsPathForTest;
st::Watch watch;
st::WindowLedger ledger;
st::Refusals refusals;     // every recogniser's verdicts at the eye pair's or output's size, per window
st::ToneClaims toneClaims; // the tone passes claimed per eye and frame
st::NearMisses nearMisses;
st::Captures captures;
// The self-check (kSelfCheckAfterMs after the first base pass): what it counts.
uint64_t checks = 0;            // recogniser verdicts the trace was handed
unsigned capturesWritten = 0;   // pass record files written with passes in them
double firstBaseMs = -1;
bool selfChecked = false;
// The guided step script ([experiment] acc_settings_steps)
st::StepScript steps;
st::LaunchPlan launch;  // which of the test run's launches this session is (the settings snapshot)
bool stepsOn = false;
double lastFlipMs = -1e18;      // the fixes' last flip (the A/B's or a step's)
int passSize = -1;              // the observed pass's target at the eye pair's or output's size: -1 not asked yet
ApiFocusTotals lastTotals{};
uint64_t lastDlssSeq = 0;
// This frame's facts the counters elsewhere don't hold.
struct FrameFacts {
    int baseTargets = -1;  // -1: no base pass draw seen
    std::string baseFormats;
    int sceneFormat = -1, velocityFormat = -1, finalFormat = -1;
    uint64_t otherDepth = 0, eyeSkipped = 0;
    int sceneEnd = 0;
    bool dlaaColour = false, dlaaDepth = false, dlaaVelocity = false;
    unsigned tallest = 0;
} ff;
// The draw or dispatch being observed.
ID3D11DeviceContext* passContext = nullptr;
bool passCompute = false;
unsigned passCount = 0, passInstances = 0, passZ = 0;
// A capture frame's pass record.
constexpr unsigned kMaxRecordPasses = 20000;
uint64_t recordingFrame = ~0ull;
bool recordStarted = false;
std::string recordText;
unsigned recordPasses = 0;
pcl::PassDesc pending;
bool havePending = false;
std::wstring lastRecordPath;
bool markerDown = false;
// The fixes' A/B ([experiment] acc_settings_ab_seconds): the fixes as configured are its ON state, none its OFF.
st::AutoAb ab;
bool abScene = false, abTone = false, abNoGap = false, abSingle = false, abCutUv = false, abMirrorStale = false,
     abDlaaOut = false;
// Sets every fix to its A/B state: as configured (ON) or none (OFF).
void set_fixes(bool nowOn) {
    fixSceneAny = nowOn && abScene;
    fixToneAny = nowOn && abTone;
    fixToneNoGap = nowOn && abNoGap;
    fixToneSingle = nowOn && abSingle;
    fixCutUv = nowOn && abCutUv;
    fixMirrorStale = nowOn && abMirrorStale;
    fixDlaaOutFormat = nowOn && abDlaaOut;
}
bool any_fix_on() {
    return fixSceneAny.load(std::memory_order_relaxed) || fixToneAny.load(std::memory_order_relaxed) ||
           fixToneNoGap.load(std::memory_order_relaxed) || fixToneSingle.load(std::memory_order_relaxed) ||
           fixCutUv.load(std::memory_order_relaxed) || fixMirrorStale.load(std::memory_order_relaxed) ||
           fixDlaaOutFormat.load(std::memory_order_relaxed);
}
bool any_fix_configured() { return abScene || abTone || abNoGap || abSingle || abCutUv || abMirrorStale || abDlaaOut; }
uint64_t lastFlipFrame = 0;
bool flippedOnce = false;
st::CaptureLimit captureLimit;
constexpr uint32_t kFlipNoticeMs = 2500, kSettingNoticeMs = 3000;
// Phase 6 (accset5): the picture probe's window, the mirrors' window, the step pictures asked for and their budget, the
// mirror View's image, the constant dumps' two frames (with the cut, then without it).
st::PictureWindow pictureWindow;
st::MirrorWindow mirrorWindow;
st::FramePatterns framePatterns;
st::OtherViews otherViews;
st::PictureWindow halfWindow;  // the fix-ON half's samples (its verdict line)
std::wstring iniPath;          // the ini this process read (configure): the steps file's require lines are checked in it
std::string setupProblem;      // a require line not met: the self-check fails with it
struct DumpedCb {
    char stage[3];
    int slot;
    ID3D11Buffer* buffer;
};
std::vector<DumpedCb> pendingDumped;
std::set<uint64_t> forcedCaptures;  // past the capture limit: the constant dumps' second frame, the mirror steps' run
std::string pictureLead;
bool pictureAsked = false, pictureMirror = false;
ComPtr<ID3D11Texture2D> mirrorCopy;
uint64_t mirrorSeenFrame = ~0ull, mirrorCopyFrame = ~0ull;
int mirrorViewW = 0, mirrorViewH = 0;
unsigned mirrorLooks = 0;
uint64_t cbDumpFrames[2] = {0, 0};
bool cbDumpArmed = false;
std::string pendingCbs;
std::set<std::pair<ID3D11Buffer*, uint64_t>> cbDumped;  // (buffer, its shadow's generation) dumped this frame
uint64_t cbDumpedFrame = ~0ull;
uint64_t toneSeenFrame = ~0ull;  // the frame whose first tone claim was seen (the constant dumps' post chain)
bool cb_dump_frame() { return on && fs.frame && fs.frame == cbDumpFrames[0]; }

// The fixes in effect, as the ledger and the capture lines say them.
const char* fixes_name() {
    const bool s = fixSceneAny.load(std::memory_order_relaxed), t = fixToneAny.load(std::memory_order_relaxed),
               g = fixToneNoGap.load(std::memory_order_relaxed), c = fixToneSingle.load(std::memory_order_relaxed),
               u = fixCutUv.load(std::memory_order_relaxed), m = fixMirrorStale.load(std::memory_order_relaxed),
               o = fixDlaaOutFormat.load(std::memory_order_relaxed);
    const bool all = s == abScene && t == abTone && g == abNoGap && c == abSingle && u == abCutUv && m == abMirrorStale &&
                     o == abDlaaOut;
    return !s && !t && !g && !c && !u && !m && !o ? "off" : all ? "on" : "some";
}
// A pass's near misses wait for its role: one another recogniser claimed is not an unclaimed pass (the AO pass is the
// tracing pass's near miss by its format). Some are logged at once whatever the role: the velocity pass's (its miss
// makes it translucency), the eye View's, the HZB's, the tone pass's rules.
struct HeldMiss {
    std::string recogniser, test, wanted, got, pass;
};
std::vector<HeldMiss> heldMisses;
std::string passRole;
bool generic_role(const std::string& r) { return r.empty() || r == "eye" || r == "eye-dispatch" || r == "none"; }
bool held_recogniser(const char* r) {
    return std::strcmp(r, "mask") == 0 || std::strcmp(r, "traces") == 0 || std::strcmp(r, "ambient") == 0 ||
           std::strcmp(r, "toneLike") == 0 || std::strcmp(r, "screenLight") == 0;
}

std::string fmt_name(int f) { return f < 0 ? std::string("none") : pcl::format_name(f); }
std::string narrow(const std::wstring& w) {
    std::string s;
    for (const wchar_t c : w)
        s += c < 128 ? static_cast<char>(c) : '?';
    return s;
}

uint32_t res_flags(ID3D11Resource* r) {
    uint32_t f = 0;
    if (!r)
        return 0;
    if (eyeDepth && r == eyeDepth.Get())
        f |= pcl::kEyeDepth;
    if (mipTwinEye.count(r))
        f |= pcl::kHzb;
    if (maskTexturesFrame == fs.frame && maskTextures.count(r))
        f |= pcl::kShadowMask;
    if (periphery_dlaa_is_output(r))
        f |= pcl::kDlssOutput;
    if (frameColourTwin)
        if (const auto it = twinTextures.find(r); it != twinTextures.end() && it->second.texture.Get() == frameColourTwin.Get())
            f |= pcl::kSceneColour;
    return f;
}

void describe_view(ID3D11View* v, pcl::Tex& t) {
    t = pcl::Tex{};
    if (!v)
        return;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    if (!r)
        return;
    t.present = true;
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
        t.dim = 2;
        t.w = d.Width;
        t.h = d.Height;
        t.format = d.Format;
        t.mips = d.MipLevels;
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
        D3D11_TEXTURE3D_DESC d{};
        static_cast<ID3D11Texture3D*>(r.Get())->GetDesc(&d);
        t.dim = 3;
        t.w = d.Width;
        t.h = d.Height;
        t.d = d.Depth;
        t.format = d.Format;
        t.mips = d.MipLevels;
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(r.Get())->GetDesc(&d);
        t.dim = 1;
        t.w = d.ByteWidth;
        t.h = 1;
    }
    t.viewFormat = t.format;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11DepthStencilView> dsv;
    if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&srv)))) {
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        srv->GetDesc(&vd);
        t.viewFormat = vd.Format;
    } else if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&rtv)))) {
        D3D11_RENDER_TARGET_VIEW_DESC vd{};
        rtv->GetDesc(&vd);
        t.viewFormat = vd.Format;
    } else if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&uav)))) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC vd{};
        uav->GetDesc(&vd);
        t.viewFormat = vd.Format;
    } else if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&dsv)))) {
        D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
        dsv->GetDesc(&vd);
        t.viewFormat = vd.Format;
    }
    t.flags = res_flags(r.Get());
}

uint32_t cb_flags_of(ID3D11Buffer* b) {
    const auto s = b ? shadows.find(b) : shadows.end();
    if (s == shadows.end())
        return 0;
    if (looks_like_view(s->second.floats))
        return pcl::kCbView;
    const double values[5] = {eyes[0].eyeSize[0], eyes[0].eyeSize[1], eyes[1].eyeRectMin[0], eyeBuffer[0], eyeBuffer[1]};
    const uint32_t bits[5] = {pcl::kCbEyeW, pcl::kCbEyeH, pcl::kCbEyeX1, pcl::kCbBufW, pcl::kCbBufH};
    uint32_t f = 0;
    const size_t n = std::min<size_t>(s->second.floats.size(), 1024);
    for (size_t i = 0; i < n; ++i) {
        const float x = s->second.floats[i];
        if (x == 0)
            continue;
        for (int k = 0; k < 5; ++k)
            if (values[k] > 0.5 && std::fabs(x - values[k]) <= 1e-4 * values[k])
                f |= bits[k];
    }
    return f;
}

void fill_desc(ID3D11DeviceContext* c, bool compute, unsigned count, unsigned instances, unsigned z, int entry,
               pcl::PassDesc& p) {
    p = pcl::PassDesc{};
    p.kind = compute                                                  ? pcl::Kind::kCS
             : entry == static_cast<int>(hooks::kDrawIndexed)          ? pcl::Kind::kDI
             : entry == static_cast<int>(hooks::kDraw)                 ? pcl::Kind::kD
             : entry == static_cast<int>(hooks::kDrawIndexedInstanced) ? pcl::Kind::kDII
                                                                       : pcl::Kind::kDIinst;
    p.count = count;
    p.instances = instances;
    p.z = z;
    p.accDlssNow = acc_dlss_now();
    ID3D11Buffer* cbs[kSlots] = {};
    if (compute) {
        ID3D11UnorderedAccessView* uavs[pcl::kRecordUavs] = {};
        c->CSGetUnorderedAccessViews(0, pcl::kRecordUavs, uavs);
        for (int i = 0; i < pcl::kRecordUavs; ++i)
            describe_view(uavs[i], p.uav[i]);
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), pcl::kRecordUavs);
        ID3D11ShaderResourceView* srvs[pcl::kRecordSrvs] = {};
        c->CSGetShaderResources(0, pcl::kRecordSrvs, srvs);
        for (int i = 0; i < pcl::kRecordSrvs; ++i)
            describe_view(srvs[i], p.srv[i]);
        release_all(reinterpret_cast<ID3D11View* const*>(srvs), pcl::kRecordSrvs);
        c->CSGetConstantBuffers(0, kSlots, cbs);
        for (int i = 0; i < kSlots; ++i)
            if (cbs[i]) {
                p.csCb[i] = {buffer_bytes(cbs[i]), cb_flags_of(cbs[i])};
                cbs[i]->Release();
            }
        return;
    }
    D3D11_VIEWPORT vp{};
    UINT n = 1;
    c->RSGetViewports(&n, &vp);
    if (n) {
        p.vp[0] = vp.TopLeftX;
        p.vp[1] = vp.TopLeftY;
        p.vp[2] = vp.Width;
        p.vp[3] = vp.Height;
        p.eye = eye_of_viewport_level(vp, p.level);
    }
    ID3D11RenderTargetView* rtvs[pcl::kRecordRts] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(pcl::kRecordRts, rtvs, &dsv);
    for (int i = 0; i < pcl::kRecordRts; ++i)
        describe_view(rtvs[i], p.rt[i]);
    describe_view(dsv, p.dsv);
    release_all(reinterpret_cast<ID3D11View* const*>(rtvs), pcl::kRecordRts);
    if (dsv)
        dsv->Release();
    ID3D11ShaderResourceView* srvs[pcl::kRecordSrvs] = {};
    c->PSGetShaderResources(0, pcl::kRecordSrvs, srvs);
    for (int i = 0; i < pcl::kRecordSrvs; ++i)
        describe_view(srvs[i], p.srv[i]);
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), pcl::kRecordSrvs);
    for (int stage = 0; stage < 2; ++stage) {
        if (stage == 0)
            c->VSGetConstantBuffers(0, kSlots, cbs);
        else
            c->PSGetConstantBuffers(0, kSlots, cbs);
        for (int i = 0; i < kSlots; ++i)
            if (cbs[i]) {
                (stage == 0 ? p.vsCb : p.psCb)[i] = {buffer_bytes(cbs[i]), cb_flags_of(cbs[i])};
                cbs[i]->Release();
                cbs[i] = nullptr;
            }
    }
    ID3D11DepthStencilState* dss = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&dss, &ref);
    if (dss) {
        D3D11_DEPTH_STENCIL_DESC d{};
        dss->GetDesc(&d);
        p.depthEnable = d.DepthEnable != 0;
        p.depthWrite = d.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO;
        p.depthFunc = static_cast<int>(d.DepthFunc);
        dss->Release();
    }
    ID3D11BlendState* bs = nullptr;
    FLOAT factor[4];
    UINT mask = 0;
    c->OMGetBlendState(&bs, factor, &mask);
    if (bs) {
        D3D11_BLEND_DESC d{};
        bs->GetDesc(&d);
        p.blend = d.RenderTarget[0].BlendEnable != 0;
        bs->Release();
    }
}

void flush_pending() {
    if (!havePending)
        return;
    havePending = false;
    if (pending.kind == pcl::Kind::kCS && (pending.role == "eye-dispatch" || pending.role.empty()))
        for (const pcl::Tex& u : pending.uav)
            if (u.present && u.dim == 3)
                pending.role = "fog";
    recordText += pcl::pass_line(pending) + "\n";
    recordText += pendingCbs;
    pendingCbs.clear();
    // P2: what our rewrites made of each dumped buffer for this pass (by now drawn): the floats that differ from ACC's
    for (const DumpedCb& d : pendingDumped) {
        const auto sh = shadows.find(d.buffer);
        if (sh == shadows.end())
            continue;
        const std::vector<float>& acc = sh->second.floats;
        for (int set = 1; set >= 0; --set) {
            const auto it = rewriteNotes[set].find(d.buffer);
            std::string l = std::string("  ours ") + (set ? "cut " : "focus view ") + d.stage + std::to_string(d.slot);
            if (it == rewriteNotes[set].end() || it->second.frame != fs.frame) {
                if (set == 1)
                    recordText += l + ": not rewritten by the cut this frame\n";
                continue;
            }
            const std::vector<float>& ours = it->second.data;
            l += " (eye " + std::to_string(it->second.eye) + "):";
            if (it->second.generation != sh->second.generation) {  // (ACC wrote the buffer again since: not comparable)
                recordText += l + " made from other contents of this buffer (ACC wrote it again since): not compared\n";
                continue;
            }
            int diffs = 0;
            char b[96];
            for (size_t i = 0; i < acc.size() && i < ours.size(); ++i)
                if (std::memcmp(&acc[i], &ours[i], 4) != 0) {
                    std::snprintf(b, sizeof(b), " [%zu] %.9g -> %.9g", i, acc[i], ours[i]);
                    l += b;
                    ++diffs;
                }
            recordText += l + (diffs ? "" : " unchanged") + "\n";
        }
    }
    pendingDumped.clear();
}

// C3: the bound buffers' floats of the pass being recorded (View buffers by their rect and size only; a buffer already
// dumped this frame with the same contents named, not dumped again), from the scene's end on, on the dump frames.
void dump_cbs(ID3D11DeviceContext* c, bool compute) {
    if (!c)
        return;
    if (cbDumpedFrame != fs.frame) {
        cbDumped.clear();
        cbDumpedFrame = fs.frame;
    }
    const auto stage = [&](const char* name, ID3D11Buffer* const (&b)[kSlots]) {
        for (int i = 0; i < kSlots; ++i) {
            if (!b[i])
                continue;
            const auto sh = shadows.find(b[i]);
            const unsigned bytes = buffer_bytes(b[i]);
            if (sh == shadows.end()) {
                pendingCbs += "  cb " + std::string(name) + std::to_string(i) + " " + std::to_string(bytes) + " B: (not shadowed)\n";
                continue;
            }
            const std::vector<float>& f = sh->second.floats;
            if (looks_like_view(f)) {
                char t[200];
                const float* rect = vec(f, fv::kViewRectMin);
                const float* size = vec(f, fv::kViewSizeAndInvSize);
                const float* buf = vec(f, fv::kBufferSizeAndInvSize);
                std::snprintf(t, sizeof(t), "  cb %s%d %u B: a View, rect %g,%g size %gx%g, buffer %gx%g\n", name, i, bytes,
                              rect[0], rect[1], size[0], size[1], buf[0], buf[1]);
                pendingCbs += t;
                continue;
            }
            if (!cbDumped.insert(std::make_pair(b[i], sh->second.generation)).second) {
                pendingCbs += "  cb " + std::string(name) + std::to_string(i) + " " + std::to_string(bytes) +
                              " B: as dumped before in this frame\n";
                continue;
            }
            pendingCbs += st::cb_dump_line(name, i, bytes, f.data(), std::min<size_t>(f.size(), 512)) + "\n";
            DumpedCb dc{};
            dc.stage[0] = name[0];
            dc.stage[1] = name[1];
            dc.slot = i;
            dc.buffer = b[i];
            pendingDumped.push_back(dc);
        }
    };
    ID3D11Buffer* cbs[kSlots] = {};
    const auto release = [&] {
        for (ID3D11Buffer*& b : cbs)
            if (b) {
                b->Release();
                b = nullptr;
            }
    };
    if (compute) {
        c->CSGetConstantBuffers(0, kSlots, cbs);
        stage("cs", cbs);
        release();
    } else {
        c->VSGetConstantBuffers(0, kSlots, cbs);
        stage("vs", cbs);
        release();
        c->PSGetConstantBuffers(0, kSlots, cbs);
        stage("ps", cbs);
        release();
    }
}

// The bound state of the pass being observed, as a near miss shows it.
std::string describe_bound() {
    ID3D11DeviceContext* c = passContext;
    if (!c)
        return "no pass";
    std::string s;
    char t[160];
    if (passCompute)
        std::snprintf(t, sizeof(t), "%u x %u x %u groups", passCount, passInstances, passZ);
    else
        std::snprintf(t, sizeof(t), "%u x %u", passCount, passInstances);
    s += t;
    const auto tex = [&](ID3D11View* v, const char* lead) {
        pcl::Tex x;
        describe_view(v, x);
        if (!x.present)
            return;
        if (x.dim == 3)
            std::snprintf(t, sizeof(t), "%s%ux%ux%u %s 3D", lead, x.w, x.h, x.d, pcl::format_name(x.viewFormat).c_str());
        else if (x.dim == 1)
            std::snprintf(t, sizeof(t), "%sbuffer %u", lead, x.w);
        else
            std::snprintf(t, sizeof(t), "%s%ux%u %s 2D%s%s", lead, x.w, x.h, pcl::format_name(x.viewFormat).c_str(),
                          x.flags ? " " : "", pcl::tex_flags(x.flags).c_str());
        s += t;
    };
    if (passCompute) {
        ID3D11UnorderedAccessView* uavs[8] = {};
        c->CSGetUnorderedAccessViews(0, 8, uavs);
        s += ", UAVs [";
        bool first = true;
        for (int i = 0; i < 8; ++i)
            if (uavs[i]) {
                tex(uavs[i], first ? "" : ", ");
                first = false;
            }
        s += "]";
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), 8);
        s += ", depth no";
    } else {
        ID3D11RenderTargetView* rtvs[8] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        c->OMGetRenderTargets(8, rtvs, &dsv);
        s += ", targets [";
        bool first = true;
        for (int i = 0; i < 8; ++i)
            if (rtvs[i]) {
                tex(rtvs[i], first ? "" : ", ");
                first = false;
            }
        s += "]";
        s += dsv ? ", depth yes" : ", depth no";
        release_all(reinterpret_cast<ID3D11View* const*>(rtvs), 8);
        if (dsv)
            dsv->Release();
        D3D11_VIEWPORT vp{};
        UINT n = 1;
        c->RSGetViewports(&n, &vp);
        if (n) {
            std::snprintf(t, sizeof(t), ", viewport %g,%g %gx%g", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
            s += t;
        }
    }
    ID3D11ShaderResourceView* srvs[16] = {};
    if (passCompute)
        c->CSGetShaderResources(0, 16, srvs);
    else
        c->PSGetShaderResources(0, 16, srvs);
    s += ", inputs [";
    bool first = true;
    for (int i = 0; i < 16; ++i)
        if (srvs[i]) {
            std::snprintf(t, sizeof(t), "%st%d ", first ? "" : ", ", i);
            tex(srvs[i], t);
            first = false;
        }
    s += "]";
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), 16);
    return s;
}

// The near misses' epoch: a ledger change or a new step logs them again (never waits for the ledger).
int epoch() { return ledger.changes() + 1000 * steps.step(); }

void log_near_miss(const char* recogniser, const pcl::Verdict& v, const std::string& pass) {
    if (!nearMisses.wanted(epoch(), recogniser, v.refusal.test, v.refusal.got))
        return;
    st::log(st::tagged(st::near_miss_line(recogniser, v.refusal.test, v.refusal.wanted, v.refusal.got,
                                          pass + " (frame " + std::to_string(fs.frame) + ")")));
}

// The observed pass's first target (a draw's target 0, a dispatch's UAV 0) at the eye pair's size (or half), an eye's,
// or the output's (one eye's or the pair's): its refusals are counted (Refusals). No pass (the frame's end): yes.
bool at_eye_or_output_size() {
    if (!passContext)
        return true;
    if (passSize >= 0)
        return passSize == 1;
    ComPtr<ID3D11View> v;
    if (passCompute) {
        ID3D11UnorderedAccessView* u = nullptr;
        passContext->CSGetUnorderedAccessViews(0, 1, &u);
        v.Attach(u);
    } else {
        ID3D11RenderTargetView* r = nullptr;
        passContext->OMGetRenderTargets(1, &r, nullptr);
        v.Attach(r);
    }
    pcl::Tex t;
    describe_view(v.Get(), t);
    const auto about = [](double a, double b) { return b > 0.5 && std::fabs(a - b) < 0.5; };
    const bool eye = about(t.w, eyes[0].eyeSize[0]) && about(t.h, eyes[0].eyeSize[1]);
    const bool out = about(t.h, outputSize[1]) && (about(t.w, outputSize[0]) || about(t.w, 2 * outputSize[0]));
    passSize = t.present && t.dim == 2 && (*size_class(t.w, t.h) != 0 || eye || out) ? 1 : 0;
    return passSize == 1;
}

std::vector<st::Field> ledger_fields(bool seen) {
    std::vector<st::Field> v;
    const ApiFocusTotals& t = totals;
    const auto d = [](unsigned long long now, unsigned long long before) { return now >= before ? now - before : now; };
    char b[160];
    std::snprintf(b, sizeof(b), "%d,%d", eyes[0].valid ? 1 : 0, eyes[1].valid ? 1 : 0);
    v.push_back(st::exact_field("views", b));
    std::snprintf(b, sizeof(b), "%gx%g", eyeBuffer[0], eyeBuffer[1]);
    v.push_back(st::exact_field("eyeBuffer", b));
    std::snprintf(b, sizeof(b), "%g,%g,%gx%g/%g,%g,%gx%g", eyes[0].eyeRectMin[0], eyes[0].eyeRectMin[1], eyes[0].eyeSize[0],
                  eyes[0].eyeSize[1], eyes[1].eyeRectMin[0], eyes[1].eyeRectMin[1], eyes[1].eyeSize[0], eyes[1].eyeSize[1]);
    v.push_back(st::exact_field("eyeRects", b));
    std::snprintf(b, sizeof(b), "%g", eyes[0].valid && eyes[1].valid ? eyes[1].eyeRectMin[0] - eyes[0].eyeSize[0] : -1.0f);
    v.push_back(st::exact_field("gap", b));
    v.push_back(st::count_field("prepass", seen ? fs.prepass : 0));
    v.push_back(st::count_field("base", seen ? fs.base : 0));
    v.push_back(st::exact_field("baseTargets", ff.baseTargets < 0 ? "none" : std::to_string(ff.baseTargets) + ":" + ff.baseFormats));
    v.push_back(st::exact_field("sceneColour", fmt_name(ff.sceneFormat)));
    v.push_back(st::count_field("velocity", seen ? fs.velocity : 0));
    v.push_back(st::exact_field("velocityFormat", fmt_name(ff.velocityFormat)));
    v.push_back(st::count_field("translucent", seen ? fs.translucent : 0));
    std::snprintf(b, sizeof(b), "%zu@%ux%u", mipTwinEye.size(), hzbSize[0], hzbSize[1]);
    v.push_back(st::exact_field("hzbs", b));
    v.push_back(st::count_field("hzbBuilds", seen ? fs.hzbDispatches : 0));
    v.push_back(st::count_field("mask", d(t.maskDraws, lastTotals.maskDraws)));
    v.push_back(st::count_field("sunLight", d(t.screenLights, lastTotals.screenLights)));
    v.push_back(st::count_field("aoResamples", d(t.aoResamples, lastTotals.aoResamples)));
    v.push_back(st::count_field("traceDraws", d(t.traceDraws, lastTotals.traceDraws)));
    v.push_back(st::count_field("traceHybrids", d(t.traceHybrids, lastTotals.traceHybrids)));
    v.push_back(st::count_field("fogVolumes", fogVolumes.size()));
    v.push_back(st::count_field("eyeDraws", seen ? fs.eyeDraws : 0));
    v.push_back(st::count_field("eyeDispatches", seen ? fs.eyeDispatches : 0));
    v.push_back(st::count_field("skipNoView", d(t.skippedNoView, lastTotals.skippedNoView)));
    v.push_back(st::count_field("skipNoTwin", d(t.skippedNoTwin, lastTotals.skippedNoTwin)));
    v.push_back(st::count_field("skipOtherDepth", ff.otherDepth));
    v.push_back(st::count_field("skipEye", ff.eyeSkipped));
    const uint64_t seq = periphery_dlaa_sequence();
    v.push_back(st::count_field("accDlssEvals", seq >= lastDlssSeq ? seq - lastDlssSeq : 0));
    v.push_back(st::exact_field("sceneEnd", ff.sceneEnd == pcl::kSceneEndDlss     ? "dlss"
                                            : ff.sceneEnd == pcl::kSceneEndTaller ? "taller"
                                                                                  : "none"));
    v.push_back(st::exact_field("dlaaRan", pcl::yesno(d(t.dlaaRuns, lastTotals.dlaaRuns) > 0)));
    v.push_back(st::exact_field("dlaaColour", pcl::yesno(ff.dlaaColour)));
    v.push_back(st::exact_field("dlaaDepth", pcl::yesno(ff.dlaaDepth)));
    v.push_back(st::exact_field("dlaaVelocity", pcl::yesno(ff.dlaaVelocity)));
    std::snprintf(b, sizeof(b), "%d,%d", seen && toneMade[0] == fs.frame ? 1 : 0, seen && toneMade[1] == fs.frame ? 1 : 0);
    v.push_back(st::exact_field("tone", b));  // each eye's focus final image made this frame (composed)
    std::snprintf(b, sizeof(b), "%d,%d", seen && fs.toneDone[0] ? 1 : 0, seen && fs.toneDone[1] ? 1 : 0);
    v.push_back(st::exact_field("toneOutputPass", b));  // each eye's output-size tone pass found (after ACC's DLSS)
    v.push_back(st::exact_field("eyeScreen", pcl::yesno(d(t.toneEyeScreens, lastTotals.toneEyeScreens) > 0)));
    v.push_back(st::exact_field("finalFormat", fmt_name(ff.finalFormat)));
    v.push_back(st::exact_field("record", pcl::yesno(seen && haveRecord && recordFrame == fs.frame)));
    v.push_back(st::exact_field("atlas", pcl::yesno(seen && atlasTaken == fs.frame)));
    v.push_back(st::exact_field("mvr", std::to_string(multiViewWay.load(std::memory_order_relaxed))));
    std::snprintf(b, sizeof(b), "%dx%d", cutW, cutH);
    v.push_back(st::exact_field("cut", b));
    std::snprintf(b, sizeof(b), "%g", roomScale);
    v.push_back(st::exact_field("room", b));
    std::snprintf(b, sizeof(b), "%dx%d", focusW, focusH);
    v.push_back(st::exact_field("focus", b));
    std::snprintf(b, sizeof(b), "%dx%d", outW, outH);
    v.push_back(st::exact_field("out", b));
    v.push_back(st::count_field("cutUvRects", d(t.cutUvRects, lastTotals.cutUvRects)));  // acc_cut_uv_rewrite's UV minimums
    // our DLSS output refused by ACC's DLSS output twin this frame (the focus views black: accset6 Effects Low)
    v.push_back(st::count_field("dlssTwinRefused", d(t.dlssTwinRefused, lastTotals.dlssTwinRefused)));
    v.push_back(st::exact_field("fixes", fixes_name()));  // the settings resilience fixes this frame drew with
    return v;
}

void finish_record(uint64_t f, const std::vector<st::Field>& fields) {
    flush_pending();
    char b[96];
    std::vector<std::pair<std::string, std::string>> context;
    std::snprintf(b, sizeof(b), "%gx%g", eyeBuffer[0], eyeBuffer[1]);
    context.emplace_back("eyeBuffer", b);
    for (int e = 0; e < 2; ++e) {
        std::snprintf(b, sizeof(b), "%g,%g,%gx%g", eyes[e].eyeRectMin[0], eyes[e].eyeRectMin[1], eyes[e].eyeSize[0],
                      eyes[e].eyeSize[1]);
        context.emplace_back(e ? "eye1" : "eye0", b);
    }
    context.emplace_back("composed", config.composed ? "1" : "0");
    context.emplace_back("accDlssRunning", accDlssRunning ? "1" : "0");
    context.emplace_back("traceNoTall", traceNoTall ? "1" : "0");
    context.emplace_back("maskEyeLayout", config.maskEyeLayout ? "1" : "0");
    context.emplace_back("traceInEye", config.traceInEye ? "1" : "0");
    context.emplace_back("aoUpscale", config.aoUpscale ? "1" : "0");
    context.emplace_back("lightEyeLayout", config.lightEyeLayout ? "1" : "0");
    context.emplace_back("base", config.base ? "1" : "0");
    context.emplace_back("after", config.after ? "1" : "0");
    context.emplace_back("sceneAnyFormat", fixSceneAny.load(std::memory_order_relaxed) ? "1" : "0");
    context.emplace_back("toneAnyFinal", fixToneAny.load(std::memory_order_relaxed) ? "1" : "0");
    context.emplace_back("toneNoGap", fixToneNoGap.load(std::memory_order_relaxed) ? "1" : "0");
    context.emplace_back("toneSingleClaim", fixToneSingle.load(std::memory_order_relaxed) ? "1" : "0");
    context.emplace_back("cutUvRewrite", fixCutUv.load(std::memory_order_relaxed) ? "1" : "0");
    context.emplace_back("mirrorStaleView", fixMirrorStale.load(std::memory_order_relaxed) ? "1" : "0");
    context.emplace_back("dlaaOutputFormat", fixDlaaOutFormat.load(std::memory_order_relaxed) ? "1" : "0");
    context.emplace_back("cbDump", cb_dump_frame() ? "acc-and-ours" : "no");
    const std::string text = st::record_header(f, watch.current(), fields, context) + recordText;
    const std::wstring path = captures_path(L"acc-passes-" + std::to_wstring(f) + L".txt");
    bool written = false;
    if (FILE* out = open_write(path.c_str(), L"wb")) {
        written = std::fwrite(text.data(), 1, text.size(), out) == text.size();
        std::fclose(out);
    }
    lastRecordPath = path;
    if (written && recordPasses > 0)
        ++capturesWritten;
    char line[160];
    std::snprintf(line, sizeof(line), "acc pipeline: capture frame %llu (fixes=%s): %u passes recorded%s",
                  static_cast<unsigned long long>(f), fixes_name(), recordPasses,
                  written ? "" : " (the file could not be written)");
    st::log(st::tagged(std::string(line) + (written ? " in " + narrow(path) : std::string())));
    recordText.clear();
    recordStarted = false;
    recordingFrame = ~0ull;
}

void arm_capture(uint64_t at) {
    captures.arm(at);
}

// The fixes' A/B at a frame's end: a flip logged, shown in the headset, and captured once 60 frames on (the ledger change
// it brings arms none of its own: frame_end).
void ab_frame() {
    if (!ab.active() || steps.running())  // (the step script holds the fixes while it runs)
        return;
    const int flip = ab.tick(qpc_ms());
    if (!flip)
        return;
    const bool nowOn = flip > 0;
    set_fixes(nowOn);
    const uint64_t f = frame.load(std::memory_order_relaxed);
    lastFlipFrame = f;
    lastFlipMs = qpc_ms();
    flippedOnce = true;
    st::log(st::tagged(st::ab_line(nowOn, f, ab.seconds(), ab.flips())));
    const std::string line = "automatic A/B, switching every " + std::to_string(ab.seconds()) + " s (frame " +
                             std::to_string(f) + ")";
    simqvfr::games::game_notice(nowOn ? "ACC fixes ON" : "ACC fixes OFF", line.c_str(), kFlipNoticeMs);
    if (on)
        arm_capture(f + st::Captures::kAfterChange);
}

// The fixes set by the step script (its halves): a change logged and shown, like the A/B's flips.
void step_fixes(bool nowOn, uint64_t f, int k) {
    const bool was = any_fix_on();
    const bool want = nowOn && any_fix_configured();
    set_fixes(nowOn);
    if (was == want)
        return;
    lastFlipFrame = f;
    lastFlipMs = qpc_ms();
    flippedOnce = true;
    st::log(st::tagged(std::string("acc pipeline: fixes ") + (nowOn ? "ON" : "OFF") + " (frame " + std::to_string(f) +
                       "); step " + std::to_string(k) + "/" + std::to_string(steps.count()) +
                       (nowOn ? ", its first half (or put back)" : ", its second half")));
    const int halfS = k >= 1 && k <= steps.count() ? static_cast<int>(steps.half_ms(k) / 1000 + 0.5) : 8;
    const std::string line = "step " + std::to_string(k) + "/" + std::to_string(steps.count()) + ", " + std::to_string(halfS) +
                             " s (acc_cut_uv_rewrite and the other fixes " + (nowOn ? "on)" : "off)");
    simqvfr::games::game_notice(nowOn ? "fix ON" : "fix OFF", line.c_str(), kFlipNoticeMs);
}

// The step script at a frame's end: its events logged, shown in the headset, captured; the tag of every trace line.
// `changeSeen`: this frame closed a ledger window whose was, now line changed a field other than the fixes' own, in a
// window clear of the fixes' flips (the caller's test). Ctrl+Alt+N moves a waiting step on.
bool nextDown = false;
void step_frame(uint64_t f, double now, bool changeSeen) {
    if (!stepsOn)
        return;
    const bool nHeld = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                       (GetAsyncKeyState('N') & 0x8000);
    const bool key = nHeld && !nextDown;
    nextDown = nHeld;
    if (!steps.armed() && fs.frame == f && fs.base > st::StepScript::kOnTrackBaseDraws) {
        steps.on_track(now);
        st::log(st::tagged("acc step: on track (frame " + std::to_string(f) + ", " + std::to_string(fs.base) +
                           " base-pass draws): the guided test's card, then step 1 of " + std::to_string(steps.count())));
    }
    if (key && steps.running())
        st::log(st::tagged("acc mark: Ctrl+Alt+N (frame " + std::to_string(f) + ")"));
    for (const st::StepScript::Event& e : steps.tick(now, changeSeen, key)) {
        const int n = steps.count();
        const std::string kn = std::to_string(e.step) + "/" + std::to_string(n);
        switch (e.kind) {
            case st::StepScript::Kind::kIntro:
                st::log(st::tagged("acc step: the guided test begins (frame " + std::to_string(f) + ")"));
                {
                    const std::string title = "Launch " + std::to_string(launch.number) + " of 3: " + launch.condition +
                                              (!launch.mismatch.empty() ? ", settings NOT as intended"
                                               : launch.allAsIntended ? ", all settings as intended"
                                                                      : "");
                    simqvfr::games::game_notice(title.c_str(),
                                                "Guided test: change the setting the card names in ACC's menu, then put it back "
                                                "when asked. Ctrl+Alt+N skips ahead.",
                                                static_cast<uint32_t>(st::StepScript::kIntroMs));
                }
                break;
            case st::StepScript::Kind::kBegin: {
                st::set_step_tag(steps.tag());
                st::log(st::step_begin_line(e.step, n, steps.at(e.step).title, f) + " " + steps.tag());
                const std::string title = "Step " + kn;
                simqvfr::games::game_notice(title.c_str(), steps.at(e.step).instruction.c_str(),
                                            static_cast<uint32_t>(st::StepScript::kCardMs));
                step_fixes(true, f, e.step);
                halfWindow = st::PictureWindow{};  // (a "nochange" step's fix-ON half starts at its card)
                break;
            }
            case st::StepScript::Kind::kChanged:
                st::log(st::tagged(st::step_changed_line(e.step, n, e.how, f)));
                halfWindow = st::PictureWindow{};  // (the fix-ON half starts)
                break;
            case st::StepScript::Kind::kCaptureOn:
            case st::StepScript::Kind::kCaptureOff: {
                const bool fixOn = e.kind == st::StepScript::Kind::kCaptureOn;
                st::log(st::tagged("acc step: " + kn + " capture with the fixes " + (fixOn ? "ON" : "OFF") + " (frame " +
                                   std::to_string(f + 1) + ")"));
                arm_capture(f + 1);
                forcedCaptures.insert(f + 1);  // (phase 7: a step's own capture is never dropped by the limit)
                // C2: the four views' pictures (a Mirrors step: the mirror View's image too), at the next composed frame
                pictureLead = "launch" + std::to_string(launch.number) + "-step" + std::to_string(e.step) + "-fixes" +
                              (fixOn ? "ON" : "OFF");
                const std::string& title = steps.at(e.step).title;
                pictureMirror = title.find("irror") != std::string::npos;
                pictureAsked = true;
                // a Mirrors step: three more frames captured in a row (frames with and without the mirror View: ACC
                // draws it on some frames only), past the capture limit
                if (pictureMirror)
                    for (uint64_t k = 2; k <= 4; ++k) {
                        arm_capture(f + k);
                        forcedCaptures.insert(f + k);
                    }
                // C3 (phase 7): the constant dumps, at each step's captures: ACC's own and ours beside them, for the
                // same frame (a diagnostic never changes the picture: no frame with the cut left off any more)
                cbDumpFrames[0] = f + 1;
                if (!cbDumpArmed) {
                    cbDumpArmed = true;
                    st::log(st::tagged("acc pipeline: constant dumps in each step capture's pass record: ACC's buffers from "
                                       "the scene's end on and, below each, the floats our rewrites changed"));
                }
                break;
            }
            case st::StepScript::Kind::kHalf:
                st::log(st::tagged("acc verdict: step " + kn + " fix ON: " + halfWindow.verdict()));
                halfWindow = st::PictureWindow{};
                step_fixes(false, f, e.step);
                break;
            case st::StepScript::Kind::kRestore: {
                st::log(st::tagged(st::step_restore_line(e.step, n, f)));
                const std::string title = "Put it back: " + steps.at(e.step).title;
                simqvfr::games::game_notice(title.c_str(), "the setting as it was before this step (Ctrl+Alt+N when done)",
                                            static_cast<uint32_t>(st::StepScript::kCardMs));
                step_fixes(true, f, e.step);
                break;
            }
            case st::StepScript::Kind::kPutBack:
                st::log(st::tagged(st::step_put_back_line(e.step, n, e.how, f)));
                break;
            case st::StepScript::Kind::kDone:
                step_fixes(true, f, n);
                st::set_step_tag(steps.tag());
                st::log(st::tagged(st::step_done_line(n, f)));
                simqvfr::games::game_notice("Done.", launch.doneText.c_str(), 30000);
                if (config.settingsAbSeconds)  // the A/B by the clock again
                    ab.start(config.settingsAbSeconds, now);
                break;
        }
    }
}

// ---- Phase 4's costs and misses, per ledger window -----------------------------------------------------------------
// The outputs a pass could not be drawn into for want of a twin, by kind, size and format ("an output without a twin").
std::map<std::string, uint64_t> noTwins;
// The totals at the last window's close: the window's twins made, eye-layout colour textures made (and MB), second
// tone claims refused, captures and their CPU.
ApiFocusTotals costMark{};
unsigned capturesMark = 0;
double captureMsWindow = 0;
void cost_lines() {
    if (!noTwins.empty()) {
        std::vector<std::pair<uint64_t, std::string>> v;
        for (const auto& [k, n] : noTwins)
            v.emplace_back(n, k);
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string l = "acc pipeline: outputs without a twin:";
        for (size_t i = 0; i < v.size() && i < 6; ++i)
            l += (i ? ", " : " ") + v[i].second + " x" + std::to_string(v[i].first);
        if (v.size() > 6)
            l += ", +" + std::to_string(v.size() - 6) + " more";
        st::log(st::tagged(l));
        noTwins.clear();
    }
    char t[400];
    std::snprintf(t, sizeof(t), "acc pipeline: cost: twins made %llu, eye-layout colour textures made %llu (%.0f MB), "
                  "an eye's second tone pass in a frame %llu, captures %u (%.1f ms)",
                  static_cast<unsigned long long>(totals.twinTextures - costMark.twinTextures),
                  static_cast<unsigned long long>(totals.virtualColourMade - costMark.virtualColourMade),
                  totals.virtualColourMB - costMark.virtualColourMB,
                  static_cast<unsigned long long>(totals.toneSecondClaims - costMark.toneSecondClaims),
                  capturesWritten - capturesMark, captureMsWindow);
    st::log(st::tagged(t));
    costMark = totals;
    capturesMark = capturesWritten;
    captureMsWindow = 0;
}

// The pass's held near misses: logged if no recogniser claimed it.
void release_held() {
    if (generic_role(passRole))
        for (const HeldMiss& m : heldMisses)
            if (nearMisses.wanted(epoch(), m.recogniser, m.test, m.got))
                st::log(st::tagged(st::near_miss_line(m.recogniser, m.test, m.wanted, m.got, m.pass)));
    heldMisses.clear();
    passRole.clear();
}

}  // namespace

void configure(const wchar_t* ini) {
    iniPath = ini ? ini : L"";
    wantedOn = ini && GetPrivateProfileIntW(L"experiment", L"acc_settings_trace", 0, ini) != 0;
    stepsWanted = ini && GetPrivateProfileIntW(L"experiment", L"acc_settings_steps", 0, ini) != 0;
}

void start() {
    on = on || wantedOn;
    ab = st::AutoAb{};
    flippedOnce = false;
    captureLimit = st::CaptureLimit{};
    abScene = fixSceneAny.load(std::memory_order_relaxed);
    abTone = fixToneAny.load(std::memory_order_relaxed);
    abNoGap = fixToneNoGap.load(std::memory_order_relaxed);
    abSingle = fixToneSingle.load(std::memory_order_relaxed);
    abCutUv = fixCutUv.load(std::memory_order_relaxed);
    abMirrorStale = fixMirrorStale.load(std::memory_order_relaxed);
    abDlaaOut = fixDlaaOutFormat.load(std::memory_order_relaxed);
    if (config.settingsAbSeconds && on && stepsWanted) {  // (the A/B flips the fixes only while the guided steps run)
        ab.start(config.settingsAbSeconds, qpc_ms());
        st::log("acc pipeline: the fixes' A/B (acc_settings_ab_seconds=" + std::to_string(config.settingsAbSeconds) +
                "): ON now (scene colour any format " + (abScene ? "1" : "0") + ", tone any final format " +
                (abTone ? "1" : "0") + "), flipped OFF and ON every " + std::to_string(config.settingsAbSeconds) +
                " s by itself; fixes= in the ledger says which");
        if (!any_fix_configured())
            st::log("acc pipeline: the fixes' A/B: both fix keys are 0, so ON and OFF are the same");
    }
    st::set_step_tag("");
    if (!on) {
        if (stepsWanted)
            st::log("acc step: acc_settings_steps=1 but acc_settings_trace=0: no step script (it needs the trace)");
        return;
    }
    watch = st::Watch{};
    ledger = st::WindowLedger{};
    refusals.clear();
    toneClaims.clear();
    nearMisses = st::NearMisses{};
    captures = st::Captures{};
    checks = 0;
    capturesWritten = 0;
    firstBaseMs = -1;
    selfChecked = false;
    lastFlipMs = -1e18;
    passSize = -1;
    steps = st::StepScript{};
    stepsOn = false;
    pictureWindow = st::PictureWindow{};
    mirrorWindow = st::MirrorWindow{};
    pictureAsked = false;
    mirrorCopy.Reset();
    mirrorSeenFrame = mirrorCopyFrame = ~0ull;
    cbDumpFrames[0] = cbDumpFrames[1] = 0;
    cbDumpArmed = false;
    pendingCbs.clear();
    framePatterns = st::FramePatterns{};
    forcedCaptures.clear();
    otherViews = st::OtherViews{};
    halfWindow = st::PictureWindow{};
    setupProblem.clear();
    pendingDumped.clear();
    lastTotals = totals;
    lastDlssSeq = periphery_dlaa_sequence();
    ff = FrameFacts{};
    st::log("acc pipeline: the settings trace is on (acc_settings_trace): the ledger at the first base pass and a tick every "
            "5 s (was, now when a window differs; flapping fields; refusals and tone claims per window), near misses of "
            "the recognisers, captures at the first tick, after each change, each flip of the fixes' A/B and each guided "
            "step, at most one per 5 s; a self-check 60 s after the first base pass; Ctrl+Alt+K marks a moment (optional)");
    watch.start(filesForTest ? files : st::default_files());
    if (stepsWanted) {  // the guided step script: this launch's steps file in games\acc (beside logs\)
        launch = st::launch_of(watch.current());
        // Phase 8 (S1): every graphics key the launch file set up (games\acc\acc-launch-expected.txt) against what ACC
        // has now; a file older than 30 minutes is another launch's (ACC started some other way)
        {
            const std::filesystem::path expectedPath =
                std::filesystem::path(simqvfr::log_directory()).parent_path() / L"acc-launch-expected.txt";
            std::string text;
            if (FILE* in = nullptr; _wfopen_s(&in, expectedPath.c_str(), L"rb") == 0 && in) {
                char buf[4096];
                size_t got;
                while ((got = std::fread(buf, 1, sizeof(buf), in)) > 0 && text.size() < (1u << 20))
                    text.append(buf, got);
                std::fclose(in);
            }
            size_t compared = 0;
            long long writtenAt = 0;
            const std::vector<std::string> diffs = st::expected_differences(watch.current(), text, &compared, &writtenAt);
            const long long age = static_cast<long long>(std::time(nullptr)) - writtenAt;
            if (text.empty() || !writtenAt || age > 1800) {
                st::log("acc settings: no launch file's expectations for this session (" +
                        std::string(text.empty() ? "none written" : "written " + std::to_string(age / 60) + " min ago") +
                        "): only DLSS, FSR, AA and the intro checked");
            } else if (diffs.empty()) {
                st::log("acc settings: as the launch set them up (" + std::to_string(compared) + " graphics keys compared)");
                launch.allAsIntended = true;
            } else {
                std::string l, card;
                for (size_t k = 0; k < diffs.size(); ++k) {
                    l += (k ? "; " : "") + diffs[k];
                    if (k < 4)
                        card += (k ? "\n" : "") + diffs[k];
                }
                if (diffs.size() > 4)
                    card += "\n+" + std::to_string(diffs.size() - 4) + " more (in the log)";
                st::log("acc settings: NOT as the launch set them up (" + std::to_string(diffs.size()) + " of " +
                        std::to_string(compared) + " keys): " + l);
                launch.mismatch += (launch.mismatch.empty() ? "" : "\n") + card;
            }
        }
        st::log("acc step: launch " + std::to_string(launch.number) + " " + launch.condition +
                (launch.mismatch.empty() ? std::string() : " (settings not as intended: " + launch.mismatch + ")") +
                "; steps from " + launch.stepsFile);
        if (!launch.mismatch.empty())
            simqvfr::games::game_notice("Settings not as intended", launch.mismatch.c_str(), 15000);
        const std::wstring stepsName(launch.stepsFile.begin(), launch.stepsFile.end());
        const std::filesystem::path path = !stepsPathForTest.empty()
                                               ? std::filesystem::path(stepsPathForTest)
                                               : std::filesystem::path(simqvfr::log_directory()).parent_path() / stepsName;
        std::string bytes, errors;
        if (FILE* in = nullptr; _wfopen_s(&in, path.c_str(), L"rb") == 0 && in) {
            char buf[4096];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof(buf), in)) > 0 && bytes.size() < (1u << 20))
                bytes.append(buf, n);
            std::fclose(in);
            steps.load(st::parse_steps(bytes, &errors));
            // P1: the keys this launch needs, as this process read them (the ini the launcher handed the game)
            std::string have;
            for (const auto& [key, want] : st::parse_requires(bytes)) {
                wchar_t v[64] = {};
                const std::wstring wk(key.begin(), key.end());
                GetPrivateProfileStringW(L"experiment", wk.c_str(), L"(not set)", v, 64, iniPath.c_str());
                const std::string got = narrow(v);
                have += (have.empty() ? "" : ", ") + key + "=" + got;
                if (got != want)
                    setupProblem += (setupProblem.empty() ? "" : "; ") + key + " is " + got + " (wanted " + want + ")";
            }
            if (!have.empty())
                st::log(st::tagged("acc fixes: the steps file requires, as this launch read them: " + have +
                                   (setupProblem.empty() ? " (all as required)" : " -- NOT SET UP: " + setupProblem)));
            if (!setupProblem.empty())
                simqvfr::games::game_notice("Build not set up right", setupProblem.c_str(), 20000);
        }
        if (steps.count() > 0) {
            stepsOn = true;
            st::set_step_tag(steps.tag());
            st::log(st::tagged("acc step: the guided step script (acc_settings_steps): " + std::to_string(steps.count()) +
                               " steps from " + narrow(path.wstring()) +
                               "; user-paced: the guided test's card once on track (more than 100 base-pass draws), each "
                               "step waits for the change (the trace sees it, Ctrl+Alt+N, or 20 s), then 8 s fixes ON and "
                               "8 s OFF, then waits for the put-back (15 s at most); the A/B by the clock waits" +
                               (errors.empty() ? "" : "; lines left out: " + errors)));
        } else {
            st::log("acc step: acc_settings_steps=1 but no step read from " + narrow(path.wstring()) +
                    (errors.empty() ? " (missing or empty)" : ": " + errors) + ": no step script");
        }
    }
}

void stop() {
    // (wantedOn stays: ACC's next session starts the trace again; 2026-12-02 the trace was off from ACC's second session
    // on because this cleared it)
    on = false;
    ab = st::AutoAb{};
    steps = st::StepScript{};
    stepsOn = false;
    st::set_step_tag("");
    havePending = false;
    recordText.clear();
    recordingFrame = ~0ull;
    mirrorCopy.Reset();
    pendingCbs.clear();
}

void pass_begin(ID3D11DeviceContext* c, bool compute, unsigned count, unsigned instances, unsigned z, int entry) {
    if (!on)
        return;
    release_held();
    passContext = c;
    passSize = -1;
    // C2/C4: the mirror View's image, copied into a texture of its size after its draws (accset4: 1024x256 RGBA16F)
    if (!compute && mirrorSeenFrame == fs.frame && mirrorCopyFrame != fs.frame && mirrorLooks < 400) {
        ++mirrorLooks;
        ID3D11RenderTargetView* r = nullptr;
        c->OMGetRenderTargets(1, &r, nullptr);
        if (r) {
            ComPtr<ID3D11Resource> hold;
            D3D11_TEXTURE2D_DESC d{};
            if (ID3D11Texture2D* t = texture_of(r, hold)) {
                t->GetDesc(&d);
                if (static_cast<int>(d.Width) == mirrorViewW && static_cast<int>(d.Height) == mirrorViewH) {
                    mirrorCopy = t;
                    mirrorCopyFrame = fs.frame;
                    mirrorWindow.copied(mirrorViewW, mirrorViewH, pcl::format_name(static_cast<int>(d.Format)));
                }
            }
            r->Release();
        }
    }
    passCompute = compute;
    passCount = count;
    passInstances = instances;
    passZ = z;
    const uint64_t f = fs.frame;
    if (!captures.due(f))
        return;
    if (recordingFrame != f) {
        recordingFrame = f;
        recordStarted = false;
        recordText.clear();
        recordPasses = 0;
        havePending = false;
    }
    if (!recordStarted) {
        const bool pair = !compute && instances >= 2 && instances % 2 == 0 &&
                          (entry == static_cast<int>(hooks::kDrawIndexedInstanced) || entry == static_cast<int>(hooks::kDrawInstanced));
        if (!pair)
            return;
        recordStarted = true;
    }
    flush_pending();
    if (recordPasses >= kMaxRecordPasses)
        return;
    fill_desc(c, compute, count, instances, z, entry, pending);
    pending.index = recordPasses++;
    havePending = true;
    if (cb_dump_frame() && (ff.sceneEnd != 0 || fs.dlaaDone || toneSeenFrame == fs.frame || acc_dlss_now()))
        dump_cbs(c, compute);
}

void role(const char* r) {
    if (!on || !r || !*r)
        return;
    if (std::strcmp(r, "tone") == 0 && toneSeenFrame != fs.frame) {
        toneSeenFrame = fs.frame;
        if (havePending && cb_dump_frame() && pendingCbs.empty())
            dump_cbs(passContext, passCompute);  // (the tone pass itself)
    }
    if (passRole.empty())
        passRole = r;
    if (havePending && pending.role.empty())
        pending.role = r;
}

void near_miss(const char* recogniser, const pcl::Verdict& v) {
    if (!on)
        return;
    ++checks;  // (the self-check: the recognisers reach the trace)
    if (v.coarse && at_eye_or_output_size())
        refusals.add(recogniser, v.yes, v.yes ? nullptr : v.refusal.test);
    if (!v.near_miss())
        return;
    if (held_recogniser(recogniser)) {  // until the pass's role is known
        if (nearMisses.allowed(epoch(), recogniser, v.refusal.test, v.refusal.got))
            heldMisses.push_back({recogniser, v.refusal.test, v.refusal.wanted, v.refusal.got,
                                  describe_bound() + " (frame " + std::to_string(fs.frame) + ")"});
        return;
    }
    if (!nearMisses.wanted(epoch(), recogniser, v.refusal.test, v.refusal.got))
        return;
    st::log(st::tagged(st::near_miss_line(recogniser, v.refusal.test, v.refusal.wanted, v.refusal.got,
                                          describe_bound() + " (frame " + std::to_string(fs.frame) + ")")));
}

void no_twin(const char* kind, ID3D11RenderTargetView* target) {
    if (!on || !target)
        return;
    pcl::Tex t;
    describe_view(target, t);
    char d[160];
    std::snprintf(d, sizeof(d), "%s %ux%u %s", kind, t.w, t.h, pcl::format_name(t.viewFormat).c_str());
    ++noTwins[d];
}

void tone_claim(const char* site, int eye, const D3D11_VIEWPORT* vp, ID3D11RenderTargetView* target, int rectMatched) {
    if (!on)
        return;
    pcl::Tex t;
    describe_view(target, t);
    char d[200];
    std::snprintf(d, sizeof(d), "vp %g,%g %gx%g target %ux%u %s", vp ? vp->TopLeftX : 0.0f, vp ? vp->TopLeftY : 0.0f,
                  vp ? vp->Width : 0.0f, vp ? vp->Height : 0.0f, t.w, t.h, pcl::format_name(t.viewFormat).c_str());
    toneClaims.claim(site, eye, d, rectMatched);
}

void hzb_seen(ID3D11ShaderResourceView* const* srvs, int nSrvs, ID3D11UnorderedAccessView* const* uavs, int nUavs, int eye) {
    if (!on || eye >= 0)
        return;
    pcl::HzbFacts hf;
    for (int i = 0; i < nUavs; ++i)
        if (uavs[i]) {
            hf.anyUav = true;
            pcl::Tex x;
            describe_view(uavs[i], x);
            const bool eyeSize = x.dim == 2 && *size_class(x.w, x.h) != 0;
            if (!pcl::hzb_uav_shape(x.dim == 2, eyeSize, x.mips) && hf.uavShape) {
                hf.uavShape = false;
                char t[96];
                std::snprintf(t, sizeof(t), "%ux%u%s %s, %u mips", x.w, x.h, x.dim == 3 ? "x3D" : "",
                              pcl::format_name(x.format).c_str(), x.mips);
                hf.badUav = t;
                if (eyeSize)
                    hf.badUav += " (eye size)";
            }
        }
    for (int i = 0; i < nSrvs; ++i)
        if (srvs[i]) {
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(&r);
            if (!r)
                continue;
            if (mipTwinEye.count(r.Get()))
                hf.readsKnownHzb = true;
            else if (eyeDepth && r.Get() == eyeDepth.Get())
                hf.readsEyeDepth = true;
        }
    hf.eyeDecided = false;  // (hzb_eye answered no eye)
    near_miss("hzb_eye", pcl::hzb_build(hf, true));
}

void skip(Skip s) {
    if (!on)
        return;
    ++(s == kSkipOtherDepth ? ff.otherDepth : ff.eyeSkipped);
}

void base_targets(ID3D11RenderTargetView* const* rtvs, int n) {
    if (!on || ff.baseTargets >= 0)
        return;
    ff.baseTargets = 0;
    for (int i = 0; i < n; ++i)
        if (rtvs[i]) {
            D3D11_RENDER_TARGET_VIEW_DESC d{};
            rtvs[i]->GetDesc(&d);
            ff.baseFormats += (ff.baseTargets++ ? "," : "") + pcl::format_name(d.Format);
            if (i == 0)
                ff.sceneFormat = d.Format;
        }
}

void velocity_target(ID3D11RenderTargetView* rtv) {
    if (!on || ff.velocityFormat >= 0 || !rtv)
        return;
    D3D11_RENDER_TARGET_VIEW_DESC d{};
    rtv->GetDesc(&d);
    ff.velocityFormat = d.Format;
}

void final_format(int format) {
    if (on)
        ff.finalFormat = format;
}

void scene_end(int rule) {
    if (!on)
        return;
    ff.sceneEnd = rule;
    ff.dlaaColour = frameColourTwin != nullptr;
    ff.dlaaDepth = twinDepth != nullptr;
    ff.dlaaVelocity = frameVelocityTwin != nullptr;
}

void tallest(ID3D11View* target) {
    if (!on || !target)
        return;
    ComPtr<ID3D11Resource> hold;
    if (ID3D11Texture2D* t = texture_of(target, hold)) {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        ff.tallest = std::max(ff.tallest, static_cast<unsigned>(d.Height));
    }
}

bool census_wanted(uint64_t f) { return on && captures.due(f); }

void picture_sample(const st::PictureSample& s) {
    if (!on)
        return;
    pictureWindow.add(s);
    halfWindow.add(s);
}
bool picture_wanted(std::string& lead, bool& mirror) {
    if (!on || !pictureAsked)
        return false;
    pictureAsked = false;
    lead = pictureLead;
    mirror = pictureMirror;
    return true;
}
void picture_line(const std::string& line) { st::log(st::tagged(line)); }
void mirror_draw(const st::MirrorDraw& d) {
    if (!on)
        return;
    mirrorWindow.add(d);
    if (mirrorSeenFrame != fs.frame) {
        mirrorSeenFrame = fs.frame;
        mirrorLooks = 0;
    }
    mirrorViewW = d.viewW;
    mirrorViewH = d.viewH;
}
ID3D11Texture2D* mirror_image() { return mirrorCopy.Get(); }
bool mirror_this_frame() { return on && mirrorSeenFrame == fs.frame; }
bool cb_dump_now() { return cb_dump_frame(); }
void other_view(const st::OtherView& v) {
    if (on)
        otherViews.add(v, mirrorSeenFrame == fs.frame);
}

void frame_end() {
    if (!on) {
        ab_frame();
        return;
    }
    const uint64_t f = frame.load(std::memory_order_relaxed);
    const bool seen = fs.frame == f;
    const double now = qpc_ms();
    release_held();
    passContext = nullptr;
    if (seen && config.dlaa && fs.base > 0 && !fs.dlaaDone) {  // past_scene never said the scene ended
        pcl::Verdict v;
        v.coarse = v.explain = true;
        v.fail("scene end", [&] {
            return pcl::Why{"ACC's DLSS or a target taller than " + pcl::num(eyeBuffer[1]),
                            ff.tallest ? "the tallest target after the base pass " + std::to_string(ff.tallest)
                                       : std::string("no target after the base pass")};
        });
        ++checks;
        refusals.add("past_scene", false, v.refusal.test);
        log_near_miss("past_scene", v, "the frame's end, " + std::to_string(fs.eyeDraws) + " per-eye draws, " +
                                           std::to_string(fs.eyeDispatches) + " dispatches redrawn");
    }
    toneClaims.frame_end();
    const bool hasBase = seen && fs.base > 0;
    if (hasBase)  // (the mirror flicker: frames with and without ACC's mirror View, by the window)
        framePatterns.add(mirrorSeenFrame == f ? "mirror View drawn" : "no mirror View", fs.prepass, fs.base, fs.eyeDraws);
    if (hasBase && firstBaseMs < 0)
        firstBaseMs = now;
    const std::vector<st::Field> fields = ledger_fields(seen);
    if (recordingFrame == f) {
        const double t0 = qpc_ms();
        finish_record(f, fields);
        captureMsWindow += qpc_ms() - t0;
    }
    const st::WindowLedger::Result r = ledger.frame(f, now, hasBase, fields);
    // The step script's "the trace saw the change": a was, now of anything but the fixes' own field, in a window that
    // held no flip of the fixes (theirs change the chain by themselves).
    bool changeSeen = false;
    if (r.changed && now - lastFlipMs > st::WindowLedger::kWindowMs + 200)
        for (const std::string& name : r.changedFields)
            changeSeen = changeSeen || (name != "fixes" && name != "cutUvRects" && name != "dlssTwinRefused");  // (the fixes')
    if (r.tick) {
        cost_lines();
        for (const std::string& l : pictureWindow.tick())
            st::log(st::tagged(l));
        for (const std::string& l : mirrorWindow.lines())
            st::log(st::tagged(l));
        for (const std::string& l : framePatterns.lines())
            st::log(st::tagged(l));
        for (const std::string& l : otherViews.lines())
            st::log(st::tagged(l));
    }
    if (r.tick) {
        for (const std::string& l : refusals.lines())
            st::log(st::tagged(l));
        refusals.clear();
        for (const std::string& l : toneClaims.lines())
            st::log(st::tagged(l));
        toneClaims.clear();
        if (r.baseInWindow && capturesWritten == 0 && !captures.any_from(f)) {
            arm_capture(f + st::Captures::kAfterChange);  // the first tick with a base pass (again until one is written)
        } else if (r.changed) {
            // (a change in the windows around a flip of the fixes is the flip's: its capture is the flip's own)
            if (flippedOnce && now - lastFlipMs <= 2 * st::WindowLedger::kWindowMs)
                st::log(st::tagged("acc pipeline: the change follows the fixes' flip at frame " + std::to_string(lastFlipFrame) +
                                   ": captured with the flip"));
            else
                arm_capture(f + st::Captures::kAfterChange);
        }
    }
    // The self-check: the user knows within a minute whether the trace works (a headset card).
    if (!selfChecked && firstBaseMs >= 0 && now - firstBaseMs >= st::kSelfCheckAfterMs) {
        selfChecked = true;
        std::string notice;
        std::string line = st::self_check_line(ledger.lines(), capturesWritten, checks, &notice);
        if (!setupProblem.empty()) {
            line = "acc pipeline: self-check FAILED: build not set up right: " + setupProblem;
            notice = "Build not set up right: " + setupProblem;
        }
        st::log(st::tagged(line));
        const bool ok = line.find("self-check OK") != std::string::npos;
        simqvfr::games::game_notice(ok ? "Trace OK" : "Trace NOT working", notice.c_str(), 5000);
    }
    // Ctrl+Alt+K: the moment the user saw something, flagged in the log and captured
    const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                      (GetAsyncKeyState('K') & 0x8000);
    if (down && !markerDown) {
        st::log(st::tagged("acc mark: user flagged frame " + std::to_string(f)));
        std::thread([] { Beep(1320, 150); }).detach();
        arm_capture(f + 3);
    }
    markerDown = down;
    step_frame(f, now, changeSeen);  // (its captures armed before the schedule below looks at the next frame)
    captures.done(f);
    if (captures.due(f + 1)) {  // the next frame is a capture: its census and two gate frames
        const uint64_t lastFrame = captureLimit.last_frame();
        const double lastMs = captureLimit.last_ms();
        const bool forced = forcedCaptures.erase(f + 1) > 0;
        if (!forced && !captureLimit.allow(f + 1, now)) {
            st::log(st::tagged(st::capture_dropped_line(f + 1, lastFrame, now - lastMs)));
            captures.done(f + 1);
        } else {
            extraGates[0] = f + 1;
            extraGates[1] = f + 2;
            st::log(st::tagged("acc pipeline: capture frame " + std::to_string(f + 1) + " (fixes=" + fixes_name() +
                               "): the eye census, gates at frames " + std::to_string(f + 1) + " and " + std::to_string(f + 2) +
                               ", the pass record (logs\\captures\\acc-passes-" + std::to_string(f + 1) + ".txt)"));
        }
    }
    std::vector<st::Change> changed;
    if (watch.poll(f, now, &changed) && !changed.empty())  // the user sees the change was recorded
        simqvfr::games::game_notice("ACC setting recorded", st::settings_notice_lines(changed).c_str(), kSettingNoticeMs);
    lastTotals = totals;
    lastDlssSeq = periphery_dlaa_sequence();
    ff = FrameFacts{};
    ab_frame();  // (after this frame's ledger: it was drawn with the fixes as they were)
}

std::vector<st::Field> latest_ledger() {
    std::lock_guard guard(mutex);
    return ledger.latest();
}
std::vector<st::Field> logged_ledger() {
    std::lock_guard guard(mutex);
    return ledger.windowed();
}
void set_files_for_test(const st::Files& f) {
    std::lock_guard guard(mutex);
    files = f;
    filesForTest = true;
}
void capture_for_test(uint64_t f) {
    std::lock_guard guard(mutex);
    captures.arm(f);
}
void cb_dump_for_test(uint64_t f) {
    std::lock_guard guard(mutex);
    cbDumpFrames[0] = f;
}
std::wstring last_record_path() {
    std::lock_guard guard(mutex);
    return lastRecordPath;
}
void set_steps_for_test(const std::wstring& path) {
    std::lock_guard guard(mutex);
    stepsPathForTest = path;
}
bool wanted_for_test() { return wantedOn; }

}  // namespace focus_trace
