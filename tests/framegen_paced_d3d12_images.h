// Included in the presenter's fixture. Run before xrBeginSession so this thread alone owns the copy queue.
// Uses the existing state interface so the same gate also runs against the original wait implementation.
void image_ownership() {
    const auto require = [](bool ok, const char* stage) {
        if (ok) return;
        std::printf("framegen_paced_d3d12 gate image_ownership: %s -> CHECK\n", stage);
        std::fflush(stdout);
        ExitProcess(1);  // do not unwind resources if the real queue is still held
    };
    fakeXr = new FakeXr12(kPeriod, Blocks::InWait);
    XrGraphicsBindingD3D12KHR b{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    b.device = device.Get();
    b.queue = counting;
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.next = &b;
    ci.systemId = 1;
    XrSession session = XR_NULL_HANDLE;
    require(runtime.CreateSession(XR_NULL_HANDLE, &ci, &session) == XR_SUCCESS && fg::owns(session), "session");
    auto s = fg::own(session);
    XrSwapchainCreateInfo sc{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sc.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc.sampleCount = sc.faceCount = sc.mipCount = sc.arraySize = 1;
    sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sc.width = kW;
    sc.height = kH;
    XrSwapchain chain = XR_NULL_HANDLE;
    require(runtime.CreateSwapchain(session, &sc, &chain) == XR_SUCCESS, "chain");
    auto c = s->of(chain);
    uint32_t index = UINT32_MAX;
    require(c && runtime.AcquireSwapchainImage(chain, nullptr, &index) == XR_SUCCESS && index < c->images.size(),
            "acquisition");
    auto& image = c->images[index];
    ComPtr<ID3D12Resource> copy;
    ComPtr<ID3D12Fence> hold;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    auto desc = image.res->GetDesc();
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copy))) &&
                SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold))),
            "copy resources");
    auto* list = s->ours.begin();
    require(list && SUCCEEDED(s->ours.get()->Wait(hold.Get(), 1)), "queue hold");
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {image.res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, c->rest,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    list->CopyResource(copy.Get(), image.res.Get());
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    image.read = s->ours.submit();
    require(image.read && !fg::stand_in_read_done(chain, index), "real pending read");
    const auto wait = [&](XrDuration ns) {
        const XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, ns};
        return runtime.WaitSwapchainImage(chain, &wi);
    };
    const auto start = steady_ns();
    const XrResult poll = wait(0);
    const auto polled = steady_ns();
    const XrResult finite = wait(20'000'000);
    const auto guarded = steady_ns();
    const XrResult infinite = wait(XR_INFINITE_DURATION);
    const auto ended = steady_ns();
    const bool stillPending = !fg::stand_in_read_done(chain, index) && c->acquired == (int)index;
    const auto early = runtime.ReleaseSwapchainImage(chain, nullptr);
    require(SUCCEEDED(hold->Signal(1)) && s->ours.wait(image.read, 5000), "queue retirement");
    const bool resumed = c->acquired == (int)index && wait(0) == XR_SUCCESS && fg::stand_in_read_done(chain, index);
    const auto duplicate = wait(0);
    const auto release = runtime.ReleaseSwapchainImage(chain, nullptr);
    gate("image_ownership",
         poll == XR_TIMEOUT_EXPIRED && polled - start < 100'000'000 && finite == XR_TIMEOUT_EXPIRED &&
             guarded - polled >= 20'000'000 && guarded - polled < 200'000'000 && infinite == XR_ERROR_RUNTIME_FAILURE &&
             ended - guarded >= 2'000'000'000 && ended - guarded < 2'500'000'000 && stillPending && resumed &&
             release == XR_SUCCESS,
         "pending=" + n(stillPending) + " poll=" + n(poll) + " finite=" + n(finite) + " infinite=" + n(infinite) +
             " guard_ms=" + n((ended - guarded) / 1'000'000) + " retry=" + n(resumed));
    control("image_ownership", early == XR_ERROR_CALL_ORDER_INVALID && duplicate == XR_ERROR_CALL_ORDER_INVALID,
            "release before grant=" + n(early) + " duplicate wait=" + n(duplicate));
    c.reset();
    s.reset();
    require(runtime.DestroySession(session) == XR_SUCCESS && !fakeXr->chainErrors && debug_errors() == 0,
            "implicit destruction");
}
