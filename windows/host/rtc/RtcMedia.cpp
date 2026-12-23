#include "RtcMedia.h"
#include "../media/CapturePolicy.h"
#include "../media/DesktopSync.h"
#include <roapi.h>
#include <algorithm>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

namespace tv {

VideoPipeline::VideoPipeline(Display display,
                             std::shared_ptr<StreamStats> stats,
                             VideoCodec codec,
                             H264Profile h264Profile,
                             CaptureFitPolicy fitPolicy,
                             int initialBitrate,
                             PacketCallback onPacket,
                             std::function<void(RECT)> onBoundsChanged,
                             std::function<void()> onFatalStop,
                             std::function<void(bool)> onCursorEmbedded,
                             std::function<void(const char*)> onCursorShape,
                             bool hdr)
    : targetBitrate_(std::max(300000, initialBitrate)) {
    worker_ = std::jthread([this, display, stats = std::move(stats), codec, h264Profile, fitPolicy, hdr,
                            onPacket = std::move(onPacket),
                            onBoundsChanged = std::move(onBoundsChanged),
                            onFatalStop = std::move(onFatalStop),
                            onCursorEmbedded = std::move(onCursorEmbedded),
                            onCursorShape = std::move(onCursorShape)](std::stop_token stop) {
        Display currentDisplay = display;
        bool hdrFallback = false;
        int consecutiveErrors = 0;
        int consecutiveDesktopSwitches = 0;
        bool lastCursorEmbedded = false;
        const char* lastCursorShape = "default";
        constexpr int kMaxConsecutiveErrors = 15;
        const auto epoch = std::chrono::steady_clock::now();
        bool respawnedForDesktop = false;

        auto targetSizeFor = [&](const Display& d, int fps) -> PixelSize {
            const int nativeW = std::max(2, static_cast<int>(std::max<LONG>(0, d.bounds.right - d.bounds.left)));
            const int nativeH = std::max(2, static_cast<int>(std::max<LONG>(0, d.bounds.bottom - d.bounds.top)));
            return fittedPixelSize(nativeW, nativeH, fps, fitPolicy.limits, fitPolicy.maxWidth, fitPolicy.maxHeight);
        };

        auto refreshDisplay = [&]() -> bool {
            if (currentDisplay.window) return true;
            for (const auto& d : displays()) {
                if (d.id == currentDisplay.id) {
                    const bool boundsChanged =
                        d.bounds.left != currentDisplay.bounds.left || d.bounds.top != currentDisplay.bounds.top ||
                        d.bounds.right != currentDisplay.bounds.right || d.bounds.bottom != currentDisplay.bounds.bottom;
                    currentDisplay = d;
                    if (boundsChanged && onBoundsChanged) onBoundsChanged(d.bounds);
                    return true;
                }
            }
            return false;
        };

        struct ExitNotifier {
            VideoPipeline* self;
            ~ExitNotifier() {
                {
                    std::lock_guard lk(self->switchMutex_);
                    self->workerExited_ = true;
                }
                self->switchCv_.notify_all();
            }
        } exitNotifier{this};

        enum class ThreadExit { Stop, DesktopSwitch, AttachBusy, Fatal };

        auto waitForStop = [&](int ms) {
            std::unique_lock lk(switchMutex_);
            switchCv_.wait_for(lk, std::chrono::milliseconds(ms), [&] {
                return stop.stop_requested();
            });
        };

        auto runCaptureSession = [&](HDESK& assignedDesk, bool refreshOnStart) -> ThreadExit {
            DesktopSyncState sync = syncThreadInputDesktopDetailed(&assignedDesk);
            for (int attempt = 0;
                 attempt < 3 && !sync.attachedToInput &&
                 shouldRetryFreshThreadDesktopAttach(sync.lastError) && !stop.stop_requested();
                 ++attempt) {
                waitForStop(25);
                if (stop.stop_requested()) break;
                sync = syncThreadInputDesktopDetailed(&assignedDesk);
            }
            if (stop.stop_requested()) return ThreadExit::Stop;
            if (!sync.attachedToInput && sync.lastError == ERROR_BUSY) {
                std::lock_guard lock(stats->mutex);
                stats->error = formatHr(HRESULT_FROM_WIN32(ERROR_BUSY), "Switch to secure desktop");
                return ThreadExit::AttachBusy;
            }

            SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            struct SessionCleanup {
                HRESULT roInit;
                ~SessionCleanup() {
                    if (SUCCEEDED(roInit)) RoUninitialize();
                    SetThreadExecutionState(ES_CONTINUOUS);
                }
            } sessionCleanup{RoInitialize(RO_INIT_MULTITHREADED)};

            if (refreshOnStart) {
                bool hasPending = false;
                {
                    std::lock_guard lk(switchMutex_);
                    hasPending = pendingDisplay_.has_value();
                }
                if (!hasPending) refreshDisplay();
            }

            SoftwareBridgeRecoveryState bridgeRecovery{};
            auto applyBridgeRecoveryPolicy = [&](Desktop& d) {
                const uint64_t nowMs = GetTickCount64();
                if (bridgeRecovery.probedPid != 0 && d.isSoftwareCapture()) {
                    recordSoftwareBridgeRecoveryFailure(bridgeRecovery, nowMs);
                }
                const uint32_t suppressedPid = softwareBridgeSuppressedPid(bridgeRecovery, nowMs);
                d.setSoftwareBridgeRecoveryPolicy(
                    softwareBridgeProbeIntervalMs(bridgeRecovery),
                    suppressedPid,
                    suppressedPid != 0u ? bridgeRecovery.suppressedUntilMs : 0u);
            };
            auto attachEncoderCallback = [&](Encoder& enc, std::atomic_uint64_t& packetCount, std::atomic_bool& awaitKey) {
                enc.setPacketCallback([stats, &onPacket, &packetCount, &awaitKey](const EncodedPacket& p) {
                    packetCount.fetch_add(1, std::memory_order_relaxed);
                    // A reused encoder may still hold output from before it was set aside.
                    if (p.key) awaitKey.store(false, std::memory_order_release);
                    else if (awaitKey.load(std::memory_order_acquire)) return;
                    if (onPacket) onPacket(p, static_cast<uint32_t>(p.pts));
                    std::lock_guard lock(stats->mutex);
                    stats->frames++;
                    stats->seconds += p.encodeSeconds;
                });
            };

            // Displays left by a switch keep their device and encoder until the session ends, because
            // opening those is most of the time a switch takes. Their capture is stopped.
            struct ParkedSource {
                std::string displayId;
                std::unique_ptr<Desktop> desktop;
                std::unique_ptr<Encoder> encoder;
                std::string implementation;
                int openedFps = 0;
            };
            constexpr size_t kMaxParked = 3;
            constexpr auto kReusedKeyFrameTimeout = std::chrono::seconds(1);
            std::vector<ParkedSource> parked;
            // The other displays are opened in the background once the picture is steady, so that the
            // first switch to each is quick too. Declared after everything it uses: its destructor waits.
            constexpr auto kPrewarmDelay = std::chrono::milliseconds(1500);
            std::string prewarmId;
            std::future<std::optional<ParkedSource>> prewarm;
            std::vector<std::string> prewarmTried;
            int prewarmFps = 0;
            // displays() is not free, so ask again only when the answer could differ.
            struct PrewarmPick {
                std::vector<std::string> seen;
                std::optional<Display> display;
            };
            std::optional<PrewarmPick> nextPrewarm;
            auto prewarmAt = std::chrono::steady_clock::now() + kPrewarmDelay;
            auto isParked = [&](const std::string& id) {
                return std::any_of(parked.begin(), parked.end(), [&](const auto& p) { return p.displayId == id; });
            };
            auto park = [&](ParkedSource source) {
                std::erase_if(parked, [&](const auto& p) { return p.displayId == source.displayId; });
                if (parked.size() >= kMaxParked) parked.erase(parked.begin());
                parked.push_back(std::move(source));
            };
            auto collectPrewarmed = [&](bool wait) {
                if (!prewarm.valid()) return;
                if (!wait && prewarm.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                auto source = prewarm.get();
                if (source && !isParked(source->displayId) && source->displayId != currentDisplay.id) park(std::move(*source));
            };
            auto prewarmNext = [&](int fps) {
                const auto now = std::chrono::steady_clock::now();
                if (now < prewarmAt) return;
                prewarmAt = now + kPrewarmDelay;
                collectPrewarmed(false);
                if (prewarm.valid() || currentDisplay.window) return;
                if (fps != prewarmFps) {
                    prewarmFps = fps;
                    prewarmTried.clear();
                    std::erase_if(parked, [&](const auto& p) { return fps > p.openedFps || fps * 2 < p.openedFps; });
                }
                if (parked.size() >= kMaxParked) return;
                std::vector<std::string> skip = prewarmTried;
                skip.push_back(currentDisplay.id);
                for (const auto& p : parked) skip.push_back(p.displayId);
                if (!nextPrewarm || nextPrewarm->seen != skip) {
                    nextPrewarm = PrewarmPick{skip, std::nullopt};
                    for (const auto& d : displays()) {
                        if (std::find(skip.begin(), skip.end(), d.id) != skip.end()) continue;
                        nextPrewarm->display = d;
                        break;
                    }
                }
                if (!nextPrewarm->display) return;
                const Display d = *nextPrewarm->display;
                prewarmId = d.id;
                prewarmTried.push_back(d.id);
                const auto size = targetSizeFor(d, fps);
                const bool wantHdr = hdr && !hdrFallback && codec == VideoCodec::H265 && d.hdr;
                const int rate = std::max(300000, targetBitrate_.load(std::memory_order_relaxed));
                prewarm = std::async(std::launch::async, [d, size, fps, wantHdr, rate, codec, h264Profile]() -> std::optional<ParkedSource> {
                    struct Apartment {
                        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
                        ~Apartment() { if (SUCCEEDED(hr)) RoUninitialize(); }
                    } apartment;
                    ParkedSource source;
                    source.displayId = d.id;
                    source.openedFps = fps;
                    std::string err;
                    source.desktop = Desktop::create(d, &err, size.width, size.height, wantHdr);
                    if (!source.desktop || !source.desktop->texture() || source.desktop->isSoftwareCapture()) return std::nullopt;
                    source.encoder = selectEncoder(source.desktop->texture(), d.vendor, codec, fps, rate, source.implementation,
                                                   {}, &err, h264Profile, source.desktop->isHdrOutput());
                    if (!source.encoder || !isHardwareEncoderImplementation(source.implementation)) return std::nullopt;
                    source.desktop->suspend();
                    return source;
                });
            };
            auto takeParked = [&](const Display& d, PixelSize size, int fps, bool wantHdr, int rate) -> std::optional<ParkedSource> {
                auto it = std::find_if(parked.begin(), parked.end(), [&](const auto& p) { return p.displayId == d.id; });
                if (it == parked.end()) return std::nullopt;
                ParkedSource source = std::move(*it);
                parked.erase(it);
                if (source.desktop->width() != size.width || source.desktop->height() != size.height ||
                    fps > source.openedFps || fps * 2 < source.openedFps ||
                    !source.desktop->resume(d, wantHdr, stats->showCursor.load(std::memory_order_relaxed)))
                    return std::nullopt;
                source.encoder->setBitrate(rate);
                return source;
            };
            // Drivers limit how many encoders may be open. If a hardware one cannot be had while some are
            // parked, free those and try again, once if that does not help.
            bool parkedCostsEncoder = true;
            auto openEncoder = [&](Desktop& d, UINT vendor, int fps, int rate, std::string& implementation,
                                   const std::vector<std::string>& failed, std::string* err) -> std::unique_ptr<Encoder> {
                auto open = [&] {
                    return d.texture()
                        ? selectEncoder(d.texture(), vendor, codec, fps, rate, implementation, failed, err, h264Profile, d.isHdrOutput())
                        : selectNv12Encoder(d.width(), d.height(), codec, fps, rate, implementation, failed, err, h264Profile);
                };
                auto result = open();
                if ((!result || !isHardwareEncoderImplementation(implementation)) && !parked.empty() && parkedCostsEncoder) {
                    result.reset();
                    parked.clear();
                    result = open();
                    parkedCostsEncoder = result && isHardwareEncoderImplementation(implementation);
                }
                return result;
            };

            while (!stop.stop_requested()) {
                bool recreateRequested = false;
                bool switchRequested = false;
            std::optional<Display> pendingSwitch;
            uint64_t pendingSeq = 0;
            {
                std::lock_guard lk(switchMutex_);
                if (pendingDisplay_) {
                    pendingSwitch = std::move(pendingDisplay_);
                    pendingDisplay_.reset();
                    pendingSeq = switchSeq_;
                }
            }

            std::string iterErr;
            bool iterFailed = false;
            {
                std::atomic_uint64_t encoderPackets{0};
                std::atomic_bool awaitKey{false};
                bool reusedEncoder = false;
                std::chrono::steady_clock::time_point reusedAt{};
                HardwareEncoderWatchdog encoderWatchdog{};
                std::unique_ptr<Desktop> desktop;
                std::unique_ptr<Encoder> encoder;
                std::string implementation;
                std::vector<std::string> failed;
                int openedFps = 0;
                int appliedBitrate = 0;
                bool encoderForCpuInput = false;

                if (pendingSwitch) {
                    const int initFps = std::max(1, stats->captureFps.load(std::memory_order_relaxed));
                    const int initRate = std::max(300000, targetBitrate_.load(std::memory_order_relaxed));
                    const auto targetSize = targetSizeFor(*pendingSwitch, initFps);
                    const bool wantHdr = hdr && !hdrFallback && codec == VideoCodec::H265 && pendingSwitch->hdr;
                    std::string switchErr;
                    // Already being opened: waiting is quicker than opening it a second time.
                    if (prewarm.valid()) collectPrewarmed(prewarmId == pendingSwitch->id);
                    if (auto source = takeParked(*pendingSwitch, targetSize, initFps, wantHdr, initRate)) {
                        desktop = std::move(source->desktop);
                        encoder = std::move(source->encoder);
                        implementation = std::move(source->implementation);
                        openedFps = source->openedFps;
                        reusedEncoder = true;
                        reusedAt = std::chrono::steady_clock::now();
                    }
                    if (!reusedEncoder) desktop = Desktop::create(*pendingSwitch, &switchErr, targetSize.width, targetSize.height, wantHdr);
                    if (desktop && !reusedEncoder) {
                        encoder = openEncoder(*desktop, pendingSwitch->vendor, initFps, initRate, implementation, failed, &switchErr);
                        if (!encoder && desktop->isHdrOutput()) {
                            hdrFallback = true;
                            failed.clear();
                            desktop = Desktop::create(*pendingSwitch, &switchErr, targetSize.width, targetSize.height, false);
                            if (desktop) {
                                encoder = openEncoder(*desktop, pendingSwitch->vendor, initFps, initRate, implementation, failed, &switchErr);
                            }
                        }
                    }
                    if (!desktop || !encoder) {
                        if (!desktop && checkThreadInputDesktop().mismatch) {
                            {
                                std::lock_guard lk(switchMutex_);
                                if (!pendingDisplay_ && switchSeq_ == pendingSeq && cancelledSeq_ < pendingSeq) {
                                    pendingDisplay_ = std::move(*pendingSwitch);
                                }
                            }
                            return ThreadExit::DesktopSwitch;
                        }
                        {
                            std::lock_guard lock(stats->mutex);
                            stats->error = switchErr.empty() ? "Failed to open target display" : switchErr;
                        }
                        {
                            std::lock_guard lk(switchMutex_);
                            completedSeq_ = pendingSeq;
                            switchOk_ = false;
                        }
                        switchCv_.notify_all();
                        continue;
                    }
                    if (!reusedEncoder) openedFps = initFps;
                    appliedBitrate = initRate;
                    encoderForCpuInput = (desktop->texture() == nullptr);
                    encoderPackets.store(0, std::memory_order_release);
                    encoderWatchdog.reset(isHardwareEncoderImplementation(implementation));
                    awaitKey.store(reusedEncoder, std::memory_order_release);
                    attachEncoderCallback(*encoder, encoderPackets, awaitKey);
                    {
                        std::lock_guard lk(switchMutex_);
                        if (cancelledSeq_ >= pendingSeq) {
                            encoder.reset();
                            encoderPackets.store(0, std::memory_order_release);
                            encoderWatchdog.reset(false);
                            desktop.reset();
                            continue;
                        }
                        currentDisplay = std::move(*pendingSwitch);
                        consecutiveErrors = 0;
                        stats->forceKeyFrame.store(true, std::memory_order_release);
                        completedSeq_ = pendingSeq;
                        switchOk_ = true;
                    }
                    {
                        std::lock_guard lock(stats->mutex);
                        stats->backend = implementation;
                        stats->width = desktop->width();
                        stats->height = desktop->height();
                        stats->hdr = desktop->isHdrOutput();
                        stats->targetBitrate = appliedBitrate;
                        stats->error.clear();
                    }
                    if (onBoundsChanged) onBoundsChanged(currentDisplay.bounds);
                    resetSoftwareBridgeRecovery(bridgeRecovery);
                    switchCv_.notify_all();
                } else {
                    const int initFps = std::max(1, stats->captureFps.load(std::memory_order_relaxed));
                    const auto targetSize = targetSizeFor(currentDisplay, initFps);
                    const bool wantHdr = hdr && !hdrFallback && codec == VideoCodec::H265 && currentDisplay.hdr;
                    const int initRate = std::max(300000, targetBitrate_.load(std::memory_order_relaxed));
                    // Only there after a switch to another display failed.
                    if (auto source = takeParked(currentDisplay, targetSize, initFps, wantHdr, initRate)) {
                        desktop = std::move(source->desktop);
                        encoder = std::move(source->encoder);
                        implementation = std::move(source->implementation);
                        openedFps = source->openedFps;
                        appliedBitrate = initRate;
                        reusedEncoder = true;
                        reusedAt = std::chrono::steady_clock::now();
                        awaitKey.store(true, std::memory_order_release);
                        encoderWatchdog.reset(isHardwareEncoderImplementation(implementation));
                        attachEncoderCallback(*encoder, encoderPackets, awaitKey);
                        stats->forceKeyFrame.store(true, std::memory_order_release);
                    } else {
                        desktop = Desktop::create(currentDisplay, &iterErr, targetSize.width, targetSize.height, wantHdr);
                    }
                    if (!desktop) {
                        iterFailed = true;
                    } else {
                        applyBridgeRecoveryPolicy(*desktop);
                    }
                }

                if (!iterFailed) {
                    const char* lastCaptureMode = desktop->captureMode();
                    {
                        std::lock_guard lock(stats->mutex);
                        stats->capture = lastCaptureMode;
                        stats->colorConvert = desktop->colorConvertMode();
                        stats->hdr = desktop->isHdrOutput();
                    }

                    bool valid = false;
                    int settleRemaining = 0;
                    int lastPacedFps = 0;
                    double pacedTsUs = -1.0;
                    auto lastSent = std::chrono::steady_clock::time_point{};
                    auto next = std::chrono::steady_clock::now();
                    auto stillInterval = [&]() -> std::chrono::milliseconds {
                        static constexpr int kSettleIntervalsMs[6] = {35, 50, 70, 95, 120, 150};
                        if (settleRemaining > 0) {
                            const int idx = std::clamp(6 - settleRemaining, 0, 5);
                            return std::chrono::milliseconds(kSettleIntervalsMs[idx]);
                        }
                        return std::chrono::milliseconds(250);
                    };

                    while (!stop.stop_requested()) {
                        {
                            std::lock_guard lk(switchMutex_);
                            if (pendingDisplay_) {
                                switchRequested = true;
                                break;
                            }
                        }
                        const int fps = std::max(1, stats->captureFps.load(std::memory_order_relaxed));
                        if (valid && encoder) prewarmNext(fps);
                        const auto desiredSize = targetSizeFor(currentDisplay, fps);
                        if (desiredSize.width != desktop->width() || desiredSize.height != desktop->height()) {
                            resetSoftwareBridgeRecovery(bridgeRecovery);
                            recreateRequested = true;
                            break;
                        }
                        const bool kfPending = stats->forceKeyFrame.load(std::memory_order_relaxed);
                        const auto beforeCapture = std::chrono::steady_clock::now();
                        const auto frameInterval = std::chrono::microseconds(1000000 / fps);
                        const int displayHz = currentDisplay.refreshRate > 0 ? currentDisplay.refreshRate : 60;
                        const bool nativeRate = (fps >= displayHz - 1);
                        unsigned waitMs = 100;
                        if (valid) {
                            const auto sinceLast = beforeCapture - lastSent;
                            const auto still = stillInterval();
                            if (kfPending || sinceLast >= still) {
                                waitMs = 0;
                            } else {
                                const auto stillRemMs = std::chrono::duration_cast<std::chrono::milliseconds>(still - sinceLast).count();
                                const auto capMs = std::clamp<long long>(frameInterval.count() / 1000, 1, 16);
                                waitMs = static_cast<unsigned>(std::clamp<long long>(stillRemMs, 1, capMs));
                            }
                        }
                        auto res = desktop->captureFrame(waitMs, stats->showCursor.load(std::memory_order_relaxed), &iterErr);
                        const auto now = std::chrono::steady_clock::now();
                        if (bridgeRecovery.probedPid != 0 && desktop->isSoftwareCapture()) {
                            applyBridgeRecoveryPolicy(*desktop);
                        }
                        const char* captureMode = desktop->captureMode();
                        if (captureMode != lastCaptureMode) {
                            lastCaptureMode = captureMode;
                            std::lock_guard lock(stats->mutex);
                            stats->capture = captureMode;
                            stats->colorConvert = desktop->colorConvertMode();
                        }
                        const bool embedded = desktop->cursorEmbedded();
                        if (embedded != lastCursorEmbedded) {
                            lastCursorEmbedded = embedded;
                            if (onCursorEmbedded) onCursorEmbedded(embedded);
                        }
                        const char* shape = desktop->cursorShape();
                        if (shape != lastCursorShape) {
                            lastCursorShape = shape;
                            if (onCursorShape) onCursorShape(shape);
                        }
                        if (res == CaptureResult::DesktopSwitch) {
                            return ThreadExit::DesktopSwitch;
                        }
                        if (res == CaptureResult::Error) {
                            iterFailed = true;
                            break;
                        }
                        if (res == CaptureResult::Recreate) {
                            if (const uint32_t pid = desktop->probedBridgePid(); pid != 0) {
                                beginSoftwareBridgeRecovery(bridgeRecovery, pid);
                            } else {
                                resetSoftwareBridgeRecovery(bridgeRecovery);
                            }
                            recreateRequested = true;
                            break;
                        }
                        const bool changed = (res == CaptureResult::Frame);
                        if (changed) {
                            if (!desktop->isSoftwareCapture()) {
                                resetSoftwareBridgeRecovery(bridgeRecovery);
                            }
                            consecutiveErrors = 0;
                            consecutiveDesktopSwitches = 0;
                            settleRemaining = 6;
                        }
                        valid |= changed;

                        bool encoded = false;
                        // Resend a still frame on a fast post-motion settle burst, then every 250 ms.
                        if (valid && (changed || kfPending || now - lastSent >= stillInterval())) {
                            const int rate = std::max(300000, targetBitrate_.load(std::memory_order_relaxed));
                            bool key = stats->forceKeyFrame.exchange(false, std::memory_order_acq_rel);
                            if (encoder && (fps > openedFps || fps * 2 < openedFps || encoderForCpuInput != desktop->isSoftwareCapture())) {
                                encoder.reset();
                                encoderPackets.store(0, std::memory_order_release);
                                encoderWatchdog.reset(false);
                                failed.clear();
                            }
                            if (encoder && reusedEncoder && awaitKey.load(std::memory_order_acquire) &&
                                now - reusedAt > kReusedKeyFrameTimeout) {
                                encoder.reset();
                                encoderPackets.store(0, std::memory_order_release);
                                encoderWatchdog.reset(false);
                            }
                            std::string encErr;
                            bool encOk = true;
                            if (!encoder) {
                                encoder = openEncoder(*desktop, currentDisplay.vendor, fps, rate, implementation, failed, &encErr);
                                if (!encoder && desktop->isHdrOutput()) {
                                    hdrFallback = true;
                                    recreateRequested = true;
                                    break;
                                }
                                if (!encoder) {
                                    encOk = false;
                                } else {
                                    openedFps = fps;
                                    appliedBitrate = rate;
                                    encoderForCpuInput = (desktop->texture() == nullptr);
                                    encoderPackets.store(0, std::memory_order_release);
                                    encoderWatchdog.reset(isHardwareEncoderImplementation(implementation));
                                    reusedEncoder = false;
                                    awaitKey.store(false, std::memory_order_release);
                                    attachEncoderCallback(*encoder, encoderPackets, awaitKey);
                                    key = true;
                                    std::lock_guard lock(stats->mutex);
                                    stats->backend = implementation;
                                    stats->width = desktop->width();
                                    stats->height = desktop->height();
                                    stats->hdr = desktop->isHdrOutput();
                                    stats->targetBitrate = rate;
                                    stats->error.clear();
                                    stats->errorCode.clear();
                                }
                            } else if (appliedBitrate != rate) {
                                encoder->setBitrate(rate);
                                appliedBitrate = rate;
                                std::lock_guard lock(stats->mutex);
                                stats->targetBitrate = rate;
                            }

                            if (encOk) {
                                const double rawUs = static_cast<double>(
                                    std::chrono::duration_cast<std::chrono::microseconds>(now - epoch).count());
                                const double stepUs = 1000000.0 / static_cast<double>(fps);
                                if (pacedTsUs < 0.0 || !changed || lastPacedFps != fps) {
                                    pacedTsUs = (pacedTsUs < 0.0) ? rawUs : std::max(rawUs, pacedTsUs + 1000.0);
                                } else {
                                    const double cand = pacedTsUs + stepUs;
                                    const double err = rawUs - cand;
                                    if (err >= -stepUs * 0.45 && err <= stepUs * 0.45) {
                                        pacedTsUs = cand + err * 0.05;
                                    } else {
                                        pacedTsUs = std::max(rawUs, pacedTsUs + 1000.0);
                                    }
                                }
                                const uint32_t rtpTs90k = static_cast<uint32_t>((static_cast<uint64_t>(pacedTsUs) * 90ULL) / 1000ULL);
                                const bool isStaticSettle = !changed && !key;
                                encOk = desktop->texture()
                                    ? encoder->encode(desktop->texture(), rtpTs90k, key, &encErr, isStaticSettle)
                                    : encoder->encodeNv12(desktop->nv12Data(), rtpTs90k, key, &encErr, isStaticSettle);
                                if (encOk) {
                                    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - epoch).count();
                                    if (encoderWatchdog.recordSubmitAndCheckStalled(
                                            nowMs, encoderPackets.load(std::memory_order_acquire))) {
                                        encOk = false;
                                        encErr = "Hardware encoder produced no output (" + implementation + ")";
                                    }
                                }
                            }

                            if (encOk) {
                                lastSent = now;
                                if (!changed && settleRemaining > 0) --settleRemaining;
                                encoded = true;
                                if (consecutiveErrors > 0) {
                                    consecutiveErrors = 0;
                                    std::lock_guard lock(stats->mutex);
                                    stats->error.clear();
                                    stats->errorCode.clear();
                                }
                            } else {
                                {
                                    std::lock_guard lock(stats->mutex);
                                    stats->error = encErr;
                                    stats->errorCode.clear();
                                }
                                if (encoder) {
                                    // A parked encoder may have gone stale, over a sleep for example. That says
                                    // nothing against opening the same one afresh.
                                    if (!reusedEncoder) {
                                        invalidateEncoderCache(implementation);
                                        failed.push_back(implementation);
                                    }
                                    reusedEncoder = false;
                                    encoder.reset();
                                    encoderPackets.store(0, std::memory_order_release);
                                    encoderWatchdog.reset(false);
                                    stats->forceKeyFrame.store(true, std::memory_order_release);
                                } else {
                                    iterErr = encErr;
                                    iterFailed = true;
                                    break;
                                }
                            }
                        }

                        if (encoded) {
                            const auto afterEncode = std::chrono::steady_clock::now();
                            if (nativeRate && changed) {
                                const auto guardInterval = (frameInterval * 3) / 4;
                                next = std::max(now + guardInterval, afterEncode);
                            } else {
                                const bool resync = (lastPacedFps != fps) ||
                                    (afterEncode - next > frameInterval * 2) ||
                                    (next - afterEncode > frameInterval * 2);
                                const auto targetNext = resync
                                    ? (now + frameInterval)
                                    : (next + frameInterval);
                                next = std::max(targetNext, afterEncode);
                            }
                            lastPacedFps = fps;
                            if (next > afterEncode) {
                                std::unique_lock lk(switchMutex_);
                                switchCv_.wait_until(lk, next, [&] {
                                    return stop.stop_requested() || pendingDisplay_.has_value();
                                });
                                if (pendingDisplay_) {
                                    switchRequested = true;
                                    break;
                                }
                            }
                        } else if (std::chrono::steady_clock::now() - beforeCapture < std::chrono::milliseconds(1)) {
                            next = std::chrono::steady_clock::now() + std::min(frameInterval, std::chrono::microseconds(16000));
                            std::unique_lock lk(switchMutex_);
                            switchCv_.wait_until(lk, next, [&] {
                                return stop.stop_requested() || pendingDisplay_.has_value();
                            });
                            if (pendingDisplay_) {
                                switchRequested = true;
                                break;
                            }
                        }
                    }
                }
                if (switchRequested && !iterFailed && desktop && encoder && !currentDisplay.window &&
                    desktop->texture() && !desktop->isSoftwareCapture()) {
                    encoder->setPacketCallback({});
                    desktop->suspend();
                    park({currentDisplay.id, std::move(desktop), std::move(encoder), implementation, openedFps});
                }
            }
                if (iterFailed) {
                    if (checkThreadInputDesktop().mismatch) return ThreadExit::DesktopSwitch;
                    ++consecutiveErrors;
                    const char* errCode = resolveCaptureErrorCode(isCurrentProcessSessionLocked());
                    std::lock_guard lock(stats->mutex);
                    stats->error = iterErr.empty() ? "Windows capture failed" : iterErr;
                    stats->errorCode = errCode;
                }
                if (stop.stop_requested()) return ThreadExit::Stop;
                if (switchRequested) {
                    consecutiveErrors = 0;
                    continue;
                }
                if (recreateRequested) {
                    consecutiveErrors = 0;
                    refreshDisplay();
                    continue;
                }
                if (consecutiveErrors >= kMaxConsecutiveErrors) return ThreadExit::Fatal;
                bool hasPending = false;
                {
                    std::unique_lock lk(switchMutex_);
                    switchCv_.wait_for(lk, std::chrono::milliseconds(150), [&] {
                        return stop.stop_requested() || pendingDisplay_.has_value();
                    });
                    hasPending = pendingDisplay_.has_value();
                }
                if (!hasPending) refreshDisplay();
            }
            return ThreadExit::Stop;
        };

        while (!stop.stop_requested()) {
            HDESK assignedDesk = nullptr;
            ThreadExit exitReason = ThreadExit::Stop;
            std::thread captureThread([&] {
                exitReason = runCaptureSession(assignedDesk, respawnedForDesktop);
            });
            captureThread.join();
            if (assignedDesk) CloseDesktop(assignedDesk);
            respawnedForDesktop = false;

            if (stop.stop_requested()) break;
            int backoffMs = 0;
            if (exitReason == ThreadExit::DesktopSwitch) {
                respawnedForDesktop = true;
                stats->forceKeyFrame.store(true, std::memory_order_release);
                backoffMs = desktopRespawnBackoffMs(++consecutiveDesktopSwitches);
                if (consecutiveDesktopSwitches > 5) ++consecutiveErrors;
            } else if (exitReason == ThreadExit::AttachBusy) {
                ++consecutiveErrors;
                backoffMs = 150;
            }
            if (exitReason == ThreadExit::Fatal || consecutiveErrors >= kMaxConsecutiveErrors) {
                if (onFatalStop) onFatalStop();
                break;
            }
            if (backoffMs > 0) waitForStop(backoffMs);
        }
    });
}

VideoPipeline::~VideoPipeline() {
    if (worker_.joinable()) {
        worker_.request_stop();
        {
            std::lock_guard lk(switchMutex_);
        }
        switchCv_.notify_all();
        worker_.join();
    }
}

void VideoPipeline::setTargetBitrate(int bps) {
    targetBitrate_.store(std::max(300000, bps), std::memory_order_relaxed);
}

bool VideoPipeline::switchDisplay(Display nextDisplay) {
    std::unique_lock lk(switchMutex_);
    if (workerExited_) return false;
    const uint64_t mySeq = ++switchSeq_;
    pendingDisplay_ = std::move(nextDisplay);
    switchCv_.notify_all();
    const bool done = switchCv_.wait_for(lk, std::chrono::seconds(5), [&] {
        return workerExited_ || completedSeq_ >= mySeq;
    });
    if (!done) {
        cancelledSeq_ = std::max(cancelledSeq_, mySeq);
        if (switchSeq_ == mySeq) pendingDisplay_.reset();
        return false;
    }
    if (workerExited_) return false;
    return completedSeq_ == mySeq && switchOk_;
}

} // namespace tv
