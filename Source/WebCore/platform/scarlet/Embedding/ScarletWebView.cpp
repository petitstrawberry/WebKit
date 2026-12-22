// Native persistent WebCore Page embedding. Every call belongs to one owner
// worker. HTTP work is cloned by the host and completed back on that worker.
#include "config.h"
#include "ScarletWebView.h"
#include "ScarletEditorClient.h"
#include "ScarletChromeClient.h"
#if USE(COORDINATED_GRAPHICS)
#include "ScarletLayerTree.h"
#endif
#include "ScarletBackForwardClient.h"
#include "ScarletFrameLoaderClient.h"
#include "ScarletStorage.h"
#if ENABLE(ENCRYPTED_MEDIA)
#include "ScarletWidevine.h"
#endif
#include "DatabaseProvider.h"
#include <JavaScriptCore/JSLock.h>
#include "CookieJar.h"
#include "StorageNamespaceProvider.h"
#include "ScarletLiveLoader.h"
#include "Color.h"
#include "BackForwardController.h"
#include "CommonVM.h"
#include "Document.h"
#include "DocumentInlines.h"
#include "DocumentFullscreen.h"
#include "DocumentView.h"
#include "Element.h"
#if ENABLE(VIDEO)
#include "DOMRect.h"
#include "HTMLCollection.h"
#include "HTMLVideoElement.h"
#include "MediaPlayer.h"
#include "MemoryCache.h"
#include "MediaError.h"
#include "TimeRanges.h"
#include "HTMLNames.h"
#include <wtf/JSONValues.h>
#endif
#include "EmptyClients.h"
#include "EventHandler.h"
#include "AbortSignal.h"
#include "EventListener.h"
#include "EventNames.h"
#include "EventTargetInlines.h"
#include "DOMRect.h"
#include "HTMLCanvasElement.h"
#include "HitTestResult.h"
#include "MouseEvent.h"
#include "NodeDocument.h"
#include "FocusController.h"
#include "FrameLoadRequest.h"
#include "FrameLoader.h"
#include "FrameDestructionObserverInlines.h"
#if USE(SKIA)
#include "GraphicsContextSkia.h"
#include "PlatformDisplay.h"
#include "ScarletSkiaVulkan.h"
#include <skia/core/SkCanvas.h>
#include <skia/core/SkSurface.h>
#include <skia/core/SkColorSpace.h>
#include <skia/gpu/ganesh/GrDirectContext.h>
#else
#include "GraphicsContextCairo.h"
#endif
#include "HandleUserInputEventResult.h"
#include "HitTestRequest.h"
#include "LocalFrame.h"
#include "LocalFrameInlines.h"
#include "LocalFrameView.h"
#include "Page.h"
#include "PageIdentifier.h"
#include "PageConfiguration.h"
#include "PlatformKeyboardEvent.h"
#include "PlatformMouseEvent.h"
#include "PlatformWheelEvent.h"
#include "PointerCaptureController.h"
#include "ProcessWarming.h"
#if USE(CAIRO)
#include "RefPtrCairo.h"
#endif
#include "ResourceRequest.h"
#include "SandboxFlags.h"
#include "ScarletPlatform.h"
#include "ScrollbarMode.h"
#include "ScrollingCoordinatorTypes.h"
#include "ScriptController.h"
#include "Settings.h"
#include "ThreadGlobalData.h"
#include "ThreadTimers.h"
#include <pal/SessionID.h>
#include <JavaScriptCore/VM.h>
#include <wtf/MainThread.h>
#include <wtf/MonotonicTime.h>
#include <wtf/RunLoop.h>
#include <wtf/URL.h>
#include <wtf/text/CString.h>
#if USE(CAIRO)
#include <cairo.h>
#endif
#include <array>
#include <fontconfig/fontconfig.h>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <pthread.h>
#include <span>
#include <string>
#include <sys/stat.h>
#include <unordered_set>
#include <vector>

#if !PLATFORM(SCARLET) || !OS(SCARLET) || (!USE(CAIRO) && !USE(SKIA))
#error "ScarletWebView requires native Scarlet graphics"
#endif
#if ENABLE(JIT) && ENABLE(C_LOOP)
#error "ScarletWebView JIT requires the native assembly LLInt"
#endif
// LowLevelInterpreter.cpp emits the generated assembly interpreter when C_LOOP
// is disabled. Scarlet currently supports that interpreter on ARM64 ELF only.
#if !ENABLE(C_LOOP) && !(CPU(ARM64) && CPU(ADDRESS64) && defined(__ELF__))
#error "ScarletWebView assembly LLInt requires 64-bit ARM64 ELF"
#endif
extern "C" uint64_t scarlet_jsc_execution_entry_count();

using namespace WebCore;
using namespace WTF::StringLiterals;

struct ScarletWebView {
    ScarletFrameLoadState loadState;
#if USE(COORDINATED_GRAPHICS)
    // ChromeClient borrows this tree. It must outlive Page and its GraphicsLayers,
    // including failure unwinding before the explicit destroy ABI is reached.
    std::unique_ptr<ScarletLayerTree> layerTree;
    std::shared_ptr<ScarletScrollInput> scrollInput;
#endif
    RefPtr<Page> page;
    RefPtr<LocalFrame> frame;
#if USE(SKIA)
    // Accessed exclusively by the WebCore owner thread, like the page itself.
    struct PaintProfile {
        bool enabled { [] {
            const char* value = std::getenv("SCARLET_WEBVIEW_PROFILE");
            return value && !std::strcmp(value, "1");
        }() };
        bool started { false };
        MonotonicTime periodStart;
        struct Counters {
            uint64_t attempts { 0 }, failedSubmits { 0 }, full { 0 };
            uint64_t layout { 0 }, explicitFull { 0 }, dirtyFallback { 0 }, slotFull { 0 };
            uint64_t pixels { 0 }, paintLayoutMicros { 0 }, recordMicros { 0 }, submitMicros { 0 }, maxPaintMicros { 0 };
            uint64_t recordFlushMicros { 0 }, recordTreeMicros { 0 }, recordSceneMicros { 0 };
            uint64_t ticks { 0 }, tickMicros { 0 }, maxTickMicros { 0 };
            uint64_t runLoopMicros { 0 }, renderingUpdateMicros { 0 }, renderingFinalizeMicros { 0 }, sceneFlushMicros { 0 };
            uint64_t requests { 0 }, requestMicros { 0 }, maxRequestMicros { 0 };
            uint64_t gpuCompletions { 0 }, gpuCompletionMicros { 0 }, maxGpuCompletionMicros { 0 };
        } counters;
    } paintProfile;
    struct GpuSlot {
        std::unique_ptr<ScarletSkiaVulkan::Surface> surface;
        uint64_t lease { 0 };
        uint64_t imageIdentifier { 0 };
        bool pendingFullPaint { true };
        IntRect pendingDamage;
#if USE(COORDINATED_GRAPHICS)
        // Device pixels: nullopt means unknown contents, empty means current.
        // Leased allocations keep accumulating scene damage without being drawn.
        std::optional<Damage> pendingSceneDamage;
#endif
        uint32_t width { 0 }, height { 0 };
    };
    std::array<GpuSlot, 2> gpuSlots;
#if USE(COORDINATED_GRAPHICS)
    // At most one unpresented submission. A pending target is neither drawable
    // nor externally leased; the other allocation may still be held by the UI.
    struct PendingGpuFrame {
        GpuSlot* target { nullptr };
        std::unique_ptr<ScarletSkiaVulkan::Submission> submission;
        uint64_t paintedPixels { 0 };
        uint64_t generation { 0 };
        MonotonicTime submittedAt;
        bool ready { false };
    };
    std::optional<PendingGpuFrame> pendingGpuFrame;
#endif
    uint64_t nextImageIdentifier { 0 };
    ScarletSkiaVulkan::Surface* surface { nullptr };
#else
    RefPtr<cairo_surface_t> surface;
#endif
    uint32_t width { 0 };
    uint32_t height { 0 };
    double scale { 1 };
    uint64_t generation { 0 };
    unsigned short pressedButtons { 0 };
    DoublePoint previousMousePosition;
    bool hasMousePosition { false };
    std::string url;
    std::string title;
    std::string error;
    std::string inspectedText;
    SWVPaintStatistics paintStatistics { };
#if ENABLE(VIDEO)
    // Diagnostic snapshots, accessed only by the same owner as media_statistics.
    struct MediaProfile {
        bool enabled { [] {
            const char* value = std::getenv("SCARLET_WEBVIEW_PROFILE");
            return value && !std::strcmp(value, "1");
        }() };
        bool reported { false };
        uint32_t index { 0 };
        MonotonicTime lastReport;
        String currentSrc;
        String src;
        unsigned errorCode { 0 };
        String errorMessage;
    } mediaProfile;
#endif
    std::vector<uint8_t> publishedPixels;
};

namespace {
void traceTeardown(const char* stage)
{
    if (std::getenv("SCARLET_GC_DIAGNOSTICS"))
        std::fprintf(stderr, "SCARLET_WEBVIEW_TEARDOWN stage=%s\n", stage);
}

pthread_mutex_t initializationMutex = PTHREAD_MUTEX_INITIALIZER;
pthread_t owner;
std::atomic<bool> initialized { false };
std::atomic<bool> shutDown { false };
JSC::VM* terminationVM { nullptr }; // Published/revoked under initializationMutex.
std::unordered_set<ScarletWebView*> views;

bool ensureFontCacheDirectory(const std::string& path)
{
    if (path.empty())
        return false;
    // Create only missing components. Existing directories (including their
    // permissions) and non-directory paths are never changed.
    for (size_t end = 1; end <= path.size(); ++end) {
        if (end != path.size() && path[end] != '/')
            continue;
        std::string component = path.substr(0, end);
        struct stat info;
        if (!stat(component.c_str(), &info)) {
            if (!S_ISDIR(info.st_mode))
                return false;
            continue;
        }
        if (errno != ENOENT)
            return false;
        if (mkdir(component.c_str(), 0755) && errno != EEXIST)
            return false;
        if (stat(component.c_str(), &info) || !S_ISDIR(info.st_mode))
            return false;
    }
    return true;
}

void prepareFontCacheDirectories(FcConfig* fonts)
{
    FcStrList* directories = FcConfigGetCacheDirs(fonts);
    if (!directories)
        return;
    while (const FcChar8* directory = FcStrListNext(directories))
        ensureFontCacheDirectory(reinterpret_cast<const char*>(directory));
    FcStrListDone(directories);
}

bool validBytes(SWVBytes bytes, size_t limit)
{
    return bytes.length <= limit && (!bytes.length || bytes.data);
}
String fromBytes(SWVBytes bytes)
{
    return String::fromUTF8(std::span<const char>(reinterpret_cast<const char*>(bytes.data), bytes.length));
}
std::string toUTF8(const String& value)
{
    auto bytes = value.utf8();
    return { reinterpret_cast<const char*>(bytes.data()), bytes.length() };
}
SWVBytes borrow(const std::string& value)
{
    return { reinterpret_cast<const uint8_t*>(value.data()), value.size() };
}
int32_t ownerStatus()
{
    if (!initialized.load(std::memory_order_acquire) || shutDown.load(std::memory_order_acquire))
        return SWV_NOT_INITIALIZED;
    return pthread_equal(owner, pthread_self()) ? SWV_OK : SWV_WRONG_THREAD;
}
int32_t viewStatus(ScarletWebView* view)
{
    auto status = ownerStatus();
    if (status != SWV_OK)
        return status;
    return view && views.contains(view) ? SWV_OK : SWV_INVALID_ARGUMENT;
}
constexpr uint32_t maximumPhysicalDimension = 4096;
bool validSize(uint32_t width, uint32_t height, double scale)
{
    return width && height && width <= maximumPhysicalDimension && height <= maximumPhysicalDimension
        && std::isfinite(scale) && scale >= .25 && scale <= 8
        && std::ceil(width / scale) <= 16384 && std::ceil(height / scale) <= 16384;
}
IntSize cssSize(const ScarletWebView& view)
{
    return { static_cast<int>(std::ceil(view.width / view.scale)), static_cast<int>(std::ceil(view.height / view.scale)) };
}
OptionSet<PlatformEvent::Modifier> modifiers(uint32_t flags)
{
    OptionSet<PlatformEvent::Modifier> result;
    if (flags & SWV_SHIFT) result.add(PlatformEvent::Modifier::ShiftKey);
    if (flags & SWV_CONTROL) result.add(PlatformEvent::Modifier::ControlKey);
    if (flags & SWV_ALT) result.add(PlatformEvent::Modifier::AltKey);
    if (flags & SWV_META) result.add(PlatformEvent::Modifier::MetaKey);
    if (flags & SWV_CAPS_LOCK) result.add(PlatformEvent::Modifier::CapsLockKey);
    return result;
}
bool validModifiers(uint32_t value) { return !(value & ~31u); }
void configureView(LocalFrameView& view)
{
    configureScarletFrameView(view);
}
void screenForView(ScarletWebView& view)
{
    auto size = cssSize(view);
    FloatRect rect { 0, 0, static_cast<float>(size.width()), static_cast<float>(size.height()) };
    view.loadState.viewport = rect;
    setScarletScreenConfiguration(rect, rect);
}
#if ENABLE(VIDEO)
// These getters inspect the existing DOM/player only. In particular, the 1Hz
// work profile must not measure itself by triggering layout for client rects.
RefPtr<HTMLVideoElement> mediaElementAt(ScarletWebView& view, uint32_t index, uint32_t& videoCount)
{
    videoCount = 0;
    RefPtr document = view.frame ? view.frame->document() : nullptr;
    if (!document)
        return nullptr;
    auto elements = document->getElementsByTagName(AtomString { "video"_s });
    RefPtr<HTMLVideoElement> video;
    for (unsigned i = 0; i < elements->length(); ++i) {
        RefPtr candidate = dynamicDowncast<HTMLVideoElement>(elements->item(i));
        if (!candidate)
            continue;
        if (videoCount == index)
            video = candidate;
        ++videoCount;
    }
    return video;
}

void collectMediaCounters(HTMLVideoElement& video, ScarletWebViewMediaStatistics& out)
{
    out.width = video.videoWidth();
    out.height = video.videoHeight();
    out.paused = video.paused();
    out.ended = video.ended();
    out.ready_state = static_cast<uint32_t>(video.readyState());
    out.current_time = video.currentTime();
    out.duration = video.duration();
    if (RefPtr player = video.player()) {
        out.decoded_frames = player->decodedFrameCount();
        out.dropped_frames = player->droppedFrameCount();
        if (auto metrics = player->videoPlaybackQualityMetrics())
            out.presented_frames = metrics->displayCompositedVideoFrames;
    }
}
#endif

#if USE(SKIA)
uint64_t profileMicroseconds(MonotonicTime start, MonotonicTime end)
{
    double micros = (end - start).microseconds();
    if (!(micros > 0))
        return 0;
    if (micros >= static_cast<double>(UINT64_MAX))
        return UINT64_MAX;
    return static_cast<uint64_t>(micros);
}

void addProfileCounter(uint64_t& counter, uint64_t amount)
{
    counter = amount > UINT64_MAX - counter ? UINT64_MAX : counter + amount;
}

MonotonicTime beginProfile(ScarletWebView& view)
{
    if (!view.paintProfile.enabled)
        return { };
    auto start = MonotonicTime::now();
    if (!view.paintProfile.started) {
        view.paintProfile.started = true;
        view.paintProfile.periodStart = start;
    }
    return start;
}

void reportProfile(ScarletWebView& view, MonotonicTime end)
{
    auto& profile = view.paintProfile;
    // Begin before the work: even a single long first operation is reported.
    if (!profile.enabled || (end - profile.periodStart).seconds() < 1.0)
        return;
    ScarletWebViewMediaStatistics media { };
#if ENABLE(VIDEO)
    if (RefPtr video = mediaElementAt(view, 0, media.video_count))
        collectMediaCounters(*video, media);
#endif
    String mediaTime = "none"_s;
    if (media.video_count)
        mediaTime = String::number(media.current_time);
    auto mediaTimeBytes = mediaTime.utf8();
    int skiaBudgetedResources = 0;
    size_t skiaBudgetedBytes = 0, skiaPurgeableBytes = 0, skiaLimitBytes = 0;
    // Read existing owner-context CPU counters only: no lazy context creation,
    // layout, resource purge, work-completion polling, or GPU submission.
    if (auto* display = PlatformDisplay::sharedDisplayIfExists()) {
        if (auto* context = display->skiaGrContext()) {
            context->getResourceCacheUsage(&skiaBudgetedResources, &skiaBudgetedBytes);
            skiaPurgeableBytes = context->getResourceCachePurgeableBytes();
            skiaLimitBytes = context->getResourceCacheLimit();
        }
    }
    const auto& c = profile.counters;
    auto printable = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    std::fprintf(stderr, "SCARLET_WEBVIEW_PROFILE view=%p size=%ux%u period_us=%llu attempts=%llu failed_submits=%llu full=%llu layout=%llu explicit_full=%llu dirty_fallback=%llu slot_full=%llu painted_pixels=%llu paint_layout_us=%llu record_us=%llu record_flush_us=%llu record_tree_us=%llu record_scene_us=%llu submit_us=%llu max_paint_us=%llu ticks=%llu tick_us=%llu max_tick_us=%llu runloop_us=%llu rendering_update_us=%llu rendering_finalize_us=%llu scene_flush_us=%llu complete_requests=%llu complete_request_us=%llu max_complete_request_us=%llu gpu_completions=%llu gpu_completion_us=%llu max_gpu_completion_us=%llu skia_budgeted_resources=%d skia_budgeted_bytes=%llu skia_purgeable_bytes=%llu skia_limit_bytes=%llu video_index=0 video_count=%u video_width=%u video_height=%u video_decoded=%llu video_dropped=%llu video_presented=%llu video_time=%s\n",
        static_cast<void*>(&view), view.width, view.height, printable(profileMicroseconds(profile.periodStart, end)),
        printable(c.attempts), printable(c.failedSubmits), printable(c.full), printable(c.layout), printable(c.explicitFull),
        printable(c.dirtyFallback), printable(c.slotFull), printable(c.pixels), printable(c.paintLayoutMicros),
        printable(c.recordMicros), printable(c.recordFlushMicros), printable(c.recordTreeMicros), printable(c.recordSceneMicros),
        printable(c.submitMicros), printable(c.maxPaintMicros), printable(c.ticks),
        printable(c.tickMicros), printable(c.maxTickMicros), printable(c.runLoopMicros), printable(c.renderingUpdateMicros),
        printable(c.renderingFinalizeMicros), printable(c.sceneFlushMicros), printable(c.requests), printable(c.requestMicros), printable(c.maxRequestMicros),
        printable(c.gpuCompletions), printable(c.gpuCompletionMicros), printable(c.maxGpuCompletionMicros),
        skiaBudgetedResources, printable(skiaBudgetedBytes), printable(skiaPurgeableBytes), printable(skiaLimitBytes),
        media.video_count, media.width, media.height, printable(media.decoded_frames),
        printable(media.dropped_frames), printable(media.presented_frames), reinterpret_cast<const char*>(mediaTimeBytes.data()));
    profile.counters = { };
    profile.periodStart = end;
}

// tick includes the shared RunLoop cycle and Page rendering updates; request
// completion includes synchronous resource callbacks (such as script execution).
class ProfileOperation {
public:
    enum class Kind { Tick, CompleteRequest };
    ProfileOperation(ScarletWebView& view, Kind kind)
        : m_view(view), m_kind(kind), m_start(beginProfile(view)) { }
    ~ProfileOperation()
    {
        if (!m_view.paintProfile.enabled)
            return;
        auto end = MonotonicTime::now();
        auto elapsed = profileMicroseconds(m_start, end);
        auto& c = m_view.paintProfile.counters;
        auto& count = m_kind == Kind::Tick ? c.ticks : c.requests;
        auto& total = m_kind == Kind::Tick ? c.tickMicros : c.requestMicros;
        auto& maximum = m_kind == Kind::Tick ? c.maxTickMicros : c.maxRequestMicros;
        addProfileCounter(count, 1);
        addProfileCounter(total, elapsed);
        if (elapsed > maximum)
            maximum = elapsed;
        reportProfile(m_view, end);
    }
private:
    ScarletWebView& m_view;
    Kind m_kind;
    MonotonicTime m_start;
};

// Non-overlapping tick wall phases. The RunLoop phase includes script execution
// and synchronous host/resource callbacks; it is not a pure JavaScript timer.
class ProfileTickPhase {
public:
    ProfileTickPhase(ScarletWebView& view, uint64_t& counter)
        : m_counter(counter)
        , m_enabled(view.paintProfile.enabled)
        , m_start(m_enabled ? MonotonicTime::now() : MonotonicTime { })
    { }
    ~ProfileTickPhase()
    {
        if (m_enabled)
            addProfileCounter(m_counter, profileMicroseconds(m_start, MonotonicTime::now()));
    }
private:
    uint64_t& m_counter;
    bool m_enabled;
    MonotonicTime m_start;
};

void recordPaintProfile(ScarletWebView& view, const IntRect& damage, bool neededLayout, bool explicitFull,
    bool dirtyFallback, bool slotFull, bool submitted, MonotonicTime start, MonotonicTime layoutEnd,
    MonotonicTime recordStart, MonotonicTime recordEnd, MonotonicTime end,
    std::optional<uint64_t> physicalPixels = std::nullopt)
{
    auto& c = view.paintProfile.counters;
    addProfileCounter(c.attempts, 1);
    addProfileCounter(c.failedSubmits, !submitted);
    addProfileCounter(c.full, physicalPixels
        ? *physicalPixels == static_cast<uint64_t>(view.width) * view.height
        : damage == IntRect { IntPoint { }, cssSize(view) });
    addProfileCounter(c.layout, neededLayout);
    addProfileCounter(c.explicitFull, explicitFull);
    addProfileCounter(c.dirtyFallback, dirtyFallback);
    addProfileCounter(c.slotFull, slotFull);
    FloatRect scaledDamage { damage };
    scaledDamage.scale(view.scale);
    auto physicalDamage = enclosingIntRect(scaledDamage);
    physicalDamage.intersect(IntRect { 0, 0, static_cast<int>(view.width), static_cast<int>(view.height) });
    if (submitted)
        addProfileCounter(c.pixels, physicalPixels.value_or(static_cast<uint64_t>(physicalDamage.width()) * physicalDamage.height()));
    // Page::updateRendering may already have laid out during tick. This measures
    // only updateLayoutIgnorePendingStylesheets executed by this paint call.
    addProfileCounter(c.paintLayoutMicros, profileMicroseconds(start, layoutEnd));
    addProfileCounter(c.recordMicros, profileMicroseconds(recordStart, recordEnd));
    addProfileCounter(c.submitMicros, profileMicroseconds(recordEnd, end));
    auto elapsed = profileMicroseconds(start, end);
    if (elapsed > c.maxPaintMicros)
        c.maxPaintMicros = elapsed;
    reportProfile(view, end);
}
#endif

#if USE(COORDINATED_GRAPHICS)
void discardPendingGpuFrame(ScarletWebView& view)
{
    view.layerTree->discardOutput();
}
int32_t completePendingGpuFrame(ScarletWebView& view)
{
    auto generation = view.layerTree->output()->generation();
    if (generation != view.generation) {
        view.generation = generation;
        view.page->didCompleteRenderingFrame();
    }
    return SWV_OK;
}
int32_t paintCoordinated(ScarletWebView& view)
{
    RefPtr frameView = view.frame->view();
    RefPtr document = view.frame->document();
    if (!frameView || !document) return SWV_EMPTY;
    if (!view.loadState.needsPaint && !frameView->needsLayout() && !view.layerTree->needsComposition())
        return SWV_EMPTY;
    // The damage stays recorded and is painted once the last scene is taken.
    if (view.layerTree->isAwaitingCommit())
        return SWV_EMPTY;
    document->updateLayoutIgnorePendingStylesheets();
    if (!frameView->renderView() || frameView->needsLayout() || !frameView->layoutContext().inPaintableState())
        return SWV_EMPTY;
    view.loadState.needsPaint = false;
    view.loadState.fullPaint = false;
    view.loadState.dirtyRect = { };
    if (!frameView->flushCompositingStateIncludingSubframes() || !view.layerTree->flush(*frameView)) {
        view.loadState.needsPaint = true;
        view.loadState.needsRenderingUpdate = true;
        return SWV_EMPTY;
    }
    // DOM recording is complete; display composition and GPU completion proceed
    // on the compositor even while this owner is executing script.
    view.page->willStartRenderingUpdateDisplay();
    view.page->didCompleteRenderingUpdateDisplay();
    return SWV_EMPTY;
}
#endif

int32_t paint(ScarletWebView& view)
{
#if USE(COORDINATED_GRAPHICS)
    return paintCoordinated(view);
#else
    RefPtr frameView = view.frame->view();
    RefPtr document = view.frame->document();
    if (!frameView || !document)
        return SWV_EMPTY;
    if (!view.loadState.needsPaint && !frameView->needsLayout() && view.surface)
        return SWV_OK;
    bool neededLayout = frameView->needsLayout();
#if USE(SKIA)
    auto profileStart = beginProfile(view);
    MonotonicTime profileLayoutEnd, profileRecordStart, profileRecordEnd;
#endif
    document->updateLayoutIgnorePendingStylesheets();
#if USE(SKIA)
    if (view.paintProfile.enabled)
        profileLayoutEnd = MonotonicTime::now();
#endif
    if (!frameView->renderView())
        return SWV_EMPTY;
    if (frameView->needsLayout() || !frameView->layoutContext().inPaintableState())
        return SWV_EMPTY;

    auto size = cssSize(view);
    IntRect damage { IntPoint { }, size };
#if USE(SKIA)
    ScarletWebView::GpuSlot* target = nullptr;
    for (auto& slot : view.gpuSlots) {
        if (slot.surface.get() == view.surface)
            target = &slot;
    }
    // An acquired page image is immutable until its owner lease is returned.
    if (!target || target->lease) return SWV_FAILED;
    // Layout may generate more damage. Fan it out only after layout and before
    // consuming the global invalidation, including slots leased by the UI.
    bool explicitFullPaint = view.loadState.fullPaint;
    bool dirtyFallback = view.loadState.needsPaint && view.loadState.dirtyRect.isEmpty();
    bool fullPaint = neededLayout || explicitFullPaint || dirtyFallback;
    for (auto& slot : view.gpuSlots) {
        if (fullPaint) {
            slot.pendingFullPaint = true;
            slot.pendingDamage = { };
        } else if (!slot.pendingFullPaint)
            slot.pendingDamage.unite(view.loadState.dirtyRect);
    }
    bool targetFullPaint = target->pendingFullPaint;
    if (!target->pendingFullPaint)
        damage.intersect(target->pendingDamage);
#else
    if (view.surface && !view.loadState.fullPaint && !view.loadState.dirtyRect.isEmpty())
        damage.intersect(view.loadState.dirtyRect);
#endif
    view.loadState.needsPaint = false;
    view.loadState.fullPaint = false;
    view.loadState.dirtyRect = { };
    if (damage.isEmpty()) {
#if USE(SKIA)
        target->pendingDamage = { };
        return SWV_EMPTY;
#else
        return SWV_OK;
#endif
    }
#if USE(SKIA)
    if (!view.surface) return SWV_FAILED;
    if (view.paintProfile.enabled)
        profileRecordStart = MonotonicTime::now();
    {
        GraphicsContextSkia context(*view.surface->skSurface().getCanvas(), RenderingMode::Accelerated, RenderingPurpose::DOM);
        context.save();
        context.scale(FloatSize { static_cast<float>(view.scale), static_cast<float>(view.scale) });
        context.clip(FloatRect { damage });
        context.fillRect(FloatRect { damage }, Color::white);
        frameView->paint(context, damage);
        context.restore();
    }
    if (view.paintProfile.enabled)
        profileRecordEnd = MonotonicTime::now();
    auto device = PlatformDisplay::sharedDisplay().skiaVulkanContext();
    bool submitted = device && device->submit(*view.surface);
    if (view.paintProfile.enabled)
        recordPaintProfile(view, damage, neededLayout, explicitFullPaint, dirtyFallback, targetFullPaint,
            submitted, profileStart, profileLayoutEnd, profileRecordStart, profileRecordEnd, MonotonicTime::now());
    if (!submitted) {
        view.loadState.error = "WebCore Vulkan page submission failed."_s;
        return SWV_FAILED;
    }
    // Only this allocation has caught up. Other slots retain all missed damage.
    target->pendingFullPaint = false;
    target->pendingDamage = { };
#else
    auto surface = view.surface;
    if (!surface)
        surface = adoptRef(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, view.width, view.height));
    if (cairo_surface_status(surface.get()) != CAIRO_STATUS_SUCCESS) {
        view.loadState.error = "Unable to allocate Cairo WebView framebuffer."_s;
        return SWV_FAILED;
    }
    {
        GraphicsContextCairo context(surface.get());
        context.scale(FloatSize { static_cast<float>(view.scale), static_cast<float>(view.scale) });
        context.clip(FloatRect { damage });
        context.fillRect(FloatRect { damage }, Color::white);
        // ScrollView::paint applies the actual scroll offset and viewport clip;
        // paintContents alone would incorrectly redraw the document's top.
        frameView->paint(context, damage);
        if (cairo_status(context.cr()) != CAIRO_STATUS_SUCCESS) {
            view.loadState.error = "WebCore Cairo paint failed."_s;
            return SWV_FAILED;
        }
    }
    cairo_surface_flush(surface.get());
    if (cairo_surface_status(surface.get()) != CAIRO_STATUS_SUCCESS)
        return SWV_FAILED;
    view.surface = WTF::move(surface);
    auto stride = cairo_image_surface_get_stride(view.surface.get());
    auto* bytes = cairo_image_surface_get_data(view.surface.get());
    size_t length = static_cast<size_t>(stride) * view.height;
    bool changed = view.publishedPixels.size() != length;
    if (changed)
        view.publishedPixels.resize(length);
#endif
    FloatRect scaledDamage { damage };
    scaledDamage.scale(view.scale);
    auto deviceDamage = enclosingIntRect(scaledDamage);
    deviceDamage.intersect(IntRect { 0, 0, static_cast<int>(view.width), static_cast<int>(view.height) });
    ++view.paintStatistics.paints;
    view.paintStatistics.painted_pixels += static_cast<uint64_t>(deviceDamage.width()) * deviceDamage.height();
#if USE(SKIA)
    ++view.generation;
#else
    size_t rowLength = static_cast<size_t>(deviceDamage.width()) * 4;
    for (int row = deviceDamage.y(); row < deviceDamage.maxY(); ++row) {
        size_t offset = static_cast<size_t>(row) * stride + static_cast<size_t>(deviceDamage.x()) * 4;
        if (changed || memcmp(view.publishedPixels.data() + offset, bytes + offset, rowLength)) {
            changed = true;
            memcpy(view.publishedPixels.data() + offset, bytes + offset, rowLength);
        }
    }
    if (changed)
        ++view.generation;
#endif
    return SWV_OK;
#endif // USE(COORDINATED_GRAPHICS)
}
} // namespace

extern "C" int32_t scarlet_webview_initialize(SWVBytes fontPath)
{
    if (!validBytes(fontPath, 4096) || !fontPath.length)
        return SWV_INVALID_ARGUMENT;
    // No WTF/JSC call occurs before this lock and the font check. A dedicated
    // owner worker may therefore designate itself as WebCore's main thread.
    pthread_mutex_lock(&initializationMutex);
    if (initialized) {
        auto status = shutDown ? SWV_NOT_INITIALIZED : (pthread_equal(owner, pthread_self()) ? SWV_OK : SWV_WRONG_THREAD);
        pthread_mutex_unlock(&initializationMutex);
        return status;
    }
    std::string path(reinterpret_cast<const char*>(fontPath.data), fontPath.length);
    if (path.find('\0') != std::string::npos) {
        pthread_mutex_unlock(&initializationMutex);
        return SWV_INVALID_ARGUMENT;
    }
    FcConfig* fonts = FcConfigCreate();
    bool validFonts = fonts && FcConfigParseAndLoad(fonts, reinterpret_cast<const FcChar8*>(path.c_str()), FcTrue);
    if (validFonts) {
        // The configured cache may be on a freshly mounted tmpfs. Use Scarlet's
        // supported directory mode before Fontconfig builds its own caches.
        prepareFontCacheDirectories(fonts);
        validFonts = FcConfigBuildFonts(fonts) && FcConfigSetCurrent(fonts);
    }
    if (fonts)
        FcConfigDestroy(fonts);
    if (!validFonts) {
        pthread_mutex_unlock(&initializationMutex);
        return SWV_FAILED;
    }
    owner = pthread_self();
    ScriptController::initializeMainThread();
    if (!WTF::isMainThread()) {
        pthread_mutex_unlock(&initializationMutex);
        return SWV_WRONG_THREAD;
    }
    initializeScarletLiveStrategies();
    // The default of 8 MiB is less than one decoded full HD image, so a page
    // with several images would decode them again and again while scrolling.
    // These are the sizes of a primary browser on a small device.
    MemoryCache::singleton().setCapacities(16 * MB, 32 * MB, 64 * MB);
    ProcessWarming::prewarmGlobally();
    {
        JSC::JSLockHolder locker(commonVM());
        // notifyNeedTermination only signals the VM. Preallocate its real
        // termination exception on the owner before publishing the VM; the
        // minimal embedding does not create a watchdog to do this for us.
        commonVM().ensureTerminationException();
    }
    terminationVM = &commonVM();
    initialized = true;
    pthread_mutex_unlock(&initializationMutex);
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_shutdown()
{
    auto status = ownerStatus();
    if (status != SWV_OK)
        return status;
    if (!views.empty())
        return SWV_FAILED;
    traceTeardown("before-close-storage");
    closeScarletStorage();
    traceTeardown("after-close-storage");
#if USE(SKIA)
    {
        traceTeardown("before-vm-lock");
        JSC::JSLockHolder locker(commonVM());
        traceTeardown("after-vm-lock");
        traceTeardown("before-full-gc");
        commonVM().heap.collectNow(JSC::Sync, JSC::CollectionScope::Full);
        traceTeardown("after-full-gc");
    }
    traceTeardown("after-vm-lock-release");
#endif
    traceTeardown("before-runloop-cycle");
    WTF::RunLoop::cycle();
    traceTeardown("after-runloop-cycle");
    traceTeardown("before-publication-lock");
    pthread_mutex_lock(&initializationMutex);
    terminationVM = nullptr;
    pthread_mutex_unlock(&initializationMutex);
    traceTeardown("after-publication-lock");
    // Native TLS releases m_clientData before its FontCache destructor. Stop
    // the real font timers while the current thread data still exists.
    auto& threadData = threadGlobalDataSingleton();
    traceTeardown("before-thread-data-destroy");
    threadData.destroy();
    traceTeardown("after-thread-data-destroy");
    traceTeardown("before-shared-timer-stop");
    threadData.threadTimers().setSharedTimer(nullptr);
    traceTeardown("after-shared-timer-stop");
#if USE(SKIA)
    traceTeardown("before-gpu-context-destroy");
    PlatformDisplay::destroySharedDisplay();
    traceTeardown("after-gpu-context-destroy");
#endif
    shutDown = true;
    traceTeardown("shutdown-complete");
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_request_termination()
{
    // This is the sole cross-thread ABI. Never discover/create a VM here: the
    // owner publishes its existing VM and revokes it before native teardown.
    bool diagnostics = std::getenv("SCARLET_GC_DIAGNOSTICS");
    if (diagnostics)
        std::printf("SCARLET_WEBVIEW_TERMINATION stage=before-publication-lock\n");
    pthread_mutex_lock(&initializationMutex);
    if (!initialized.load(std::memory_order_acquire) || shutDown.load(std::memory_order_acquire) || !terminationVM) {
        pthread_mutex_unlock(&initializationMutex);
        return SWV_NOT_INITIALIZED;
    }
    if (diagnostics)
        std::printf("SCARLET_WEBVIEW_TERMINATION stage=before-notify vm=%p trap_bits=%p pending=%u entries=%llu\n",
            terminationVM, terminationVM->traps().trapBitsAddress(),
            terminationVM->traps().hasTrapBit(JSC::VMTraps::NeedTermination),
            static_cast<unsigned long long>(scarlet_jsc_execution_entry_count()));
    terminationVM->notifyNeedTermination();
    if (diagnostics)
        std::printf("SCARLET_WEBVIEW_TERMINATION stage=after-notify vm=%p pending=%u\n",
            terminationVM, terminationVM->traps().hasTrapBit(JSC::VMTraps::NeedTermination));
    pthread_mutex_unlock(&initializationMutex);
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_create(const SWVConfiguration* configuration, ScarletWebView** out)
{
    if (out)
        *out = nullptr;
    auto status = ownerStatus();
    if (status != SWV_OK)
        return status;
    if (!configuration || !out || configuration->abi_version != SCARLET_WEB_VIEW_ABI_VERSION
        || configuration->script_enabled > 1 || !validSize(configuration->width, configuration->height, configuration->device_scale_factor))
        return SWV_INVALID_ARGUMENT;
    auto view = std::make_unique<ScarletWebView>();
    view->width = configuration->width;
    view->height = configuration->height;
    view->scale = configuration->device_scale_factor;
    screenForView(*view);
    auto pageConfiguration = pageConfigurationWithEmptyClients(PageIdentifier::generate(), PAL::SessionID::defaultSessionID());
    pageConfiguration.loadsSubresources = true;
    pageConfiguration.cookieJar = createScarletCookieJar();
    pageConfiguration.databaseProvider = createScarletDatabaseProvider();
    pageConfiguration.storageNamespaceProvider = createScarletStorageNamespaceProvider();
    pageConfiguration.storageNamespaceProvider->setSessionStorageQuota(5 * 1024 * 1024);
    pageConfiguration.editorClient = createScarletEditorClient();
#if USE(COORDINATED_GRAPHICS)
    view->layerTree = ScarletLayerTree::create([view = view.get()] {
        // Composition-only frames stay on the retained tree. DOM layer changes
        // use the same Page scheduler as script and layout rendering requests.
        if (view->page)
            view->page->scheduleRenderingUpdate({ RenderingUpdateStep::LayerFlush });
        else
            view->loadState.needsRenderingUpdate = true;
    });
    if (!view->layerTree)
        return SWV_FAILED;
    view->scrollInput = std::make_shared<ScarletScrollInput>([view = view.get()](const PlatformWheelEvent& event, OptionSet<WheelEventProcessingSteps> steps) {
        view->loadState.needsPaint = true;
        view->frame->eventHandler().handleWheelEvent(event, steps);
    }, [output = std::weak_ptr<ScarletLayerTree::Output>(view->layerTree->output())] {
        if (auto live = output.lock()) live->notify();
    });
    view->layerTree->setScrollInput(view->scrollInput);
    view->layerTree->setViewport(cssSize(*view), static_cast<float>(view->scale), { static_cast<int>(view->width), static_cast<int>(view->height) });
    pageConfiguration.chromeClient = createScarletChromeClient(view->loadState, *view->layerTree);
#else
    pageConfiguration.chromeClient = createScarletChromeClient(view->loadState);
#endif
    pageConfiguration.backForwardClient = createScarletBackForwardClient();
    auto* parameters = std::get_if<PageConfiguration::LocalMainFrameCreationParameters>(&pageConfiguration.mainFrameCreationParameters);
    if (!parameters)
        return SWV_FAILED;
    // This is the embedder's sandbox, independent of HTML iframe/CSP sandbox.
    // A normal live browsing context must retain its genuine network origin.
    parameters->effectiveSandboxFlags = { };
    parameters->clientCreator = [state = &view->loadState](LocalFrame& frame, FrameLoader& loader) -> UniqueRef<LocalFrameLoaderClient> {
        return makeUniqueRefWithoutRefCountedCheck<ScarletFrameLoaderClient>(frame, loader, *state);
    };
    view->page = Page::create(WTF::move(pageConfiguration));
#if ENABLE(ENCRYPTED_MEDIA)
    provideScarletMediaKeySystemTo(*view->page);
#endif
    auto& settings = view->page->settings();
#if ENABLE(ENCRYPTED_MEDIA)
    settings.setEncryptedMediaAPIEnabled(true);
#endif
    settings.setScriptEnabled(configuration->script_enabled);
    settings.setImagesEnabled(true);
    settings.setLoadsImagesAutomatically(true);
#if USE(SKIA)
    // Match the standard WebKit embedder preference; Canvas retains its
    // willReadFrequently and minimum-area choices when allocating a buffer.
    settings.setCanvasUsesAcceleratedDrawing(true);
#endif
    settings.setUseUIProcessForBackForwardItemLoading(false);
    settings.setLocalStorageEnabled(true);
    settings.setSessionStorageEnabled(true);
    settings.setCookieEnabled(true);
#if USE(COORDINATED_GRAPHICS)
    settings.setAcceleratedCompositingEnabled(true);
    settings.setForceCompositingMode(true);
    settings.setAcceleratedCompositingForFixedPositionEnabled(true);
    settings.setScrollingCoordinatorEnabled(true);
    settings.setAsyncFrameScrollingEnabled(true);
    // Standard scrolling nodes retain frame, overflow, fixed and sticky layers.
    settings.setAsyncOverflowScrollingEnabled(true);
#else
    settings.setAcceleratedCompositingEnabled(false);
#endif
#if ENABLE(VIDEO)
    #if USE(SCARLET_MEDIA)
    settings.setMediaEnabled(true);
    settings.setMediaCapabilitiesEnabled(true);
    settings.setRequestVideoFrameCallbackEnabled(true);
#else
    settings.setMediaEnabled(false);
#endif
#endif
    settings.setStandardFontFamily("serif"_s);
    settings.setSerifFontFamily("serif"_s);
    settings.setSansSerifFontFamily("sans-serif"_s);
    settings.setFixedFontFamily("monospace"_s);
    settings.setDefaultFontSize(16);
    settings.setDefaultFixedFontSize(13);
    view->page->setDeviceScaleFactor(view->scale);
    view->frame = view->page->localMainFrame();
    if (!view->frame)
        return SWV_FAILED;
    registerScarletLivePage(*view->page, view.get());
    view->frame->setView(LocalFrameView::create(*view->frame, cssSize(*view)));
    view->frame->init();
    if (!view->frame->view()) {
        unregisterScarletLivePage(*view->page);
        return SWV_FAILED;
    }
    configureView(*view->frame->view());
    view->page->focusController().setActive(true);
#if ENABLE(FULLSCREEN_API)
    view->page->settings().setFullScreenEnabled(true);
#endif
    view->page->focusController().setFocused(true);
    view->page->focusController().setFocusedFrame(view->frame.get());
    auto* pointer = view.release();
    views.insert(pointer);
    *out = pointer;
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_fullscreen_state(ScarletWebView* view, SWVFullscreenState* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out) return SWV_INVALID_ARGUMENT;
    *out = { };
#if ENABLE(FULLSCREEN_API)
    auto& state = view->loadState;
    *out = { state.fullscreenRequest, state.fullscreenRequested, state.fullscreenActive };
#endif
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_fullscreen_changed(ScarletWebView* view, uint64_t request, uint32_t active)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (active > 1) return SWV_INVALID_ARGUMENT;
#if ENABLE(FULLSCREEN_API)
    auto& state = view->loadState;
    if (request && request != state.fullscreenRequest) return SWV_STALE_REQUEST;
    state.fullscreenActive = active;
    if (request) {
        bool accepted = state.fullscreenRequested == !!active;
        if (!accepted) state.fullscreenRequested = active;
        if (auto completion = std::exchange(state.fullscreenCompletion, { }))
            completion(accepted);
    } else if (!active) {
        state.fullscreenRequested = false;
        ++state.fullscreenRequest;
        if (auto completion = std::exchange(state.fullscreenCompletion, { }))
            completion(false);
        if (RefPtr document = view->frame->document())
            document->fullscreen().fullyExitFullscreen();
    }
    state.needsRenderingUpdate = true;
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}

extern "C" int32_t scarlet_webview_exit_fullscreen(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
#if ENABLE(FULLSCREEN_API)
    auto& state = view->loadState;
    if (auto completion = std::exchange(state.fullscreenCompletion, { }))
        completion(false);
    if (RefPtr document = view->frame->document())
        document->fullscreen().fullyExitFullscreen();
    state.fullscreenRequested = false;
    ++state.fullscreenRequest;
    state.needsRenderingUpdate = true;
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}

extern "C" int32_t scarlet_webview_destroy(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
#if USE(COORDINATED_GRAPHICS)
    discardPendingGpuFrame(*view);
#endif
#if ENABLE(FULLSCREEN_API)
    if (auto completion = std::exchange(view->loadState.fullscreenCompletion, { }))
        completion(false);
#endif
    traceTeardown("before-stop-loaders");
    view->frame->loader().stopAllLoaders();
    traceTeardown("after-stop-loaders");
    unregisterScarletLivePage(*view->page);
    view->surface = nullptr;
    view->publishedPixels.clear();
#if USE(COORDINATED_GRAPHICS)
    view->layerTree->detach();
#endif
    traceTeardown("before-release-page");
    view->page = nullptr;
    traceTeardown("after-release-page");
    traceTeardown("before-release-frame");
    view->frame = nullptr;
    traceTeardown("after-release-frame");
    views.erase(view);
    traceTeardown("before-delete-view");
    delete view;
    traceTeardown("after-delete-view");
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_navigate(ScarletWebView* view, SWVBytes urlBytes)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!validBytes(urlBytes, 2 * 1024 * 1024) || !urlBytes.length)
        return SWV_INVALID_ARGUMENT;
    auto string = fromBytes(urlBytes);
    URL url { string };
    if (string.isNull() || !url.isValid())
        return SWV_INVALID_ARGUMENT;
    if (!url.protocolIsInHTTPFamily() && !url.protocolIsData() && !url.isAboutBlank())
        return SWV_UNSUPPORTED;
#if USE(COORDINATED_GRAPHICS)
    discardPendingGpuFrame(*view);
#endif
    screenForView(*view);
    view->loadState.error = { };
    view->loadState.needsPaint = true;
    view->loadState.fullPaint = true;
    FrameLoadRequest request { *view->frame, ResourceRequest { WTF::move(url) } };
    request.setIsRequestFromClientOrUserInput();
    view->frame->loader().load(WTF::move(request));
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_maximum_surface_dimension(ScarletWebView* view, uint32_t* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out) return SWV_INVALID_ARGUMENT;
    *out = maximumPhysicalDimension;
#if USE(COORDINATED_GRAPHICS)
    *out = std::min(*out, static_cast<uint32_t>(view->layerTree->maximumTextureSize()));
#endif
    return *out ? SWV_OK : SWV_FAILED;
}

extern "C" int32_t scarlet_webview_resize(ScarletWebView* view, uint32_t width, uint32_t height, double scale)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!validSize(width, height, scale))
        return SWV_INVALID_ARGUMENT;
    if (view->width == width && view->height == height && view->scale == scale)
        return SWV_OK;
#if USE(COORDINATED_GRAPHICS)
    discardPendingGpuFrame(*view);
#endif
    view->width = width;
    view->height = height;
    view->scale = scale;
#if USE(COORDINATED_GRAPHICS)
    for (auto& slot : view->gpuSlots)
        slot.pendingSceneDamage.reset();
    view->layerTree->setViewport(cssSize(*view), static_cast<float>(scale), { static_cast<int>(width), static_cast<int>(height) });
#endif
    view->hasMousePosition = false;
    view->surface = nullptr;
    view->publishedPixels.clear();
    view->loadState.needsPaint = true;
    view->loadState.fullPaint = true;
    screenForView(*view);
    view->page->setDeviceScaleFactor(scale);
    if (RefPtr frameView = view->frame->view()) {
        frameView->resize(cssSize(*view));
        frameView->setNeedsLayoutAfterViewConfigurationChange();
    }
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_reload(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
#if USE(COORDINATED_GRAPHICS)
    discardPendingGpuFrame(*view);
#endif
    view->loadState.needsPaint = true;
    view->loadState.fullPaint = true;
    view->frame->loader().reload({ }, true);
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_back(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!view->page->backForward().canGoBackOrForward(-1))
        return SWV_EMPTY;
#if USE(COORDINATED_GRAPHICS)
    discardPendingGpuFrame(*view);
#endif
    view->loadState.needsPaint = true;
    view->loadState.fullPaint = true;
    return view->page->backForward().goBack() ? SWV_OK : SWV_FAILED;
}

extern "C" int32_t scarlet_webview_forward(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!view->page->backForward().canGoBackOrForward(1))
        return SWV_EMPTY;
#if USE(COORDINATED_GRAPHICS)
    discardPendingGpuFrame(*view);
#endif
    view->loadState.needsPaint = true;
    view->loadState.fullPaint = true;
    return view->page->backForward().goForward() ? SWV_OK : SWV_FAILED;
}

extern "C" int32_t scarlet_webview_focus(ScarletWebView* view, uint32_t focused)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (focused > 1)
        return SWV_INVALID_ARGUMENT;
    view->loadState.needsPaint = true;
    view->page->focusController().setActive(focused);
    view->page->focusController().setFocused(focused);
    if (focused)
        view->page->focusController().setFocusedFrame(view->frame.get());
    else {
        // Cancel the native capture/press chain without fabricating a click.
        auto position = IntPoint { static_cast<int>(std::round(view->previousMousePosition.x())), static_cast<int>(std::round(view->previousMousePosition.y())) };
        if (RefPtr frameView = view->frame->view())
            position = frameView->viewToContents(position);
        if (view->pressedButtons || view->frame->eventHandler().mousePressed()) {
            view->page->pointerCaptureController().cancelPointer(mousePointerID, position);
            view->page->pointerCaptureController().clearUnmatchedMouseDown(mousePointerID);
        }
        view->frame->eventHandler().clear();
        if (RefPtr document = view->frame->document())
            document->updateHoverActiveState(HitTestRequest { HitTestSource::User, { HitTestRequest::Type::Release } }, nullptr);
        view->pressedButtons = 0;
        view->hasMousePosition = false;
        PlatformKeyboardEvent::setCurrentModifierState({ });
    }
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_tick(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
#if USE(SKIA)
    ProfileOperation profile(*view, ProfileOperation::Kind::Tick);
#endif
#if USE(COORDINATED_GRAPHICS)
    if (completePendingGpuFrame(*view) == SWV_FAILED)
        return SWV_FAILED;
#endif
    screenForView(*view);
    {
#if USE(SKIA)
        ProfileTickPhase phase(*view, view->paintProfile.counters.runLoopMicros);
#endif
        WTF::RunLoop::cycle();
    }
#if USE(COORDINATED_GRAPHICS)
    // Backpressure: a page which repaints on every frame must not outrun the
    // compositor. The embedder ticks again as soon as the scene is taken.
    view->loadState.renderingUpdateDeferred = view->layerTree->isAwaitingCommit();
    if (view->loadState.renderingUpdateDeferred)
        return SWV_OK;
#endif
    // This runs real animation frame callbacks, timelines, resize/scroll
    // events, observers and rendering steps; the host never executes JS.
    RefPtr frameView = view->frame->view();
#if USE(COORDINATED_GRAPHICS)
    bool performedRenderingUpdate = false;
#endif
    // Paint invalidation can reuse retained DOM state; it is not a request
    // to run animation-frame callbacks ahead of Page's scheduled update.
    if (view->loadState.needsRenderingUpdate || (frameView && frameView->needsLayout())) {
        // Clear before running callbacks: animation frames and observers may
        // request the next update while this one is being completed.
        view->loadState.needsRenderingUpdate = false;
        {
#if USE(SKIA)
            ProfileTickPhase phase(*view, view->paintProfile.counters.renderingUpdateMicros);
#endif
            view->page->updateRendering();
        }
        {
#if USE(SKIA)
            ProfileTickPhase phase(*view, view->paintProfile.counters.renderingFinalizeMicros);
#endif
            view->page->finalizeRenderingUpdate({ });
        }
#if USE(COORDINATED_GRAPHICS)
        performedRenderingUpdate = true;
#endif
    }
#if USE(COORDINATED_GRAPHICS)
    // Composition-only updates still commit new video buffers and sampled
    // layer properties, without repeating Page's DOM/rendering lifecycle.
    if (performedRenderingUpdate || view->layerTree->needsComposition()) {
        frameView = view->frame->view();
        if (frameView) {
#if USE(SKIA)
            ProfileTickPhase phase(*view, view->paintProfile.counters.sceneFlushMicros);
#endif
            if (!view->layerTree->flush(*frameView))
                view->loadState.needsRenderingUpdate = true;
        }
    }
    if (performedRenderingUpdate)
        view->page->didUpdateRendering();
#endif
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_set_wake_callback(void (*callback)(void*), void* context)
{
    auto status = ownerStatus();
    if (status != SWV_OK)
        return status;
    if (!callback) {
        WTF::RunLoop::setWakeUpCallback(nullptr);
        return SWV_OK;
    }
    WTF::RunLoop::setWakeUpCallback([callback, context] {
        callback(context);
    });
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_pump(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    WTF::RunLoop::cycle();
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_next_timer(ScarletWebView* view, uint64_t* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    *out = UINT64_MAX;
    auto& heap = threadGlobalDataSingleton().threadTimers().timerHeap();
    if (!heap.isEmpty()) {
        auto delay = heap.first()->time - MonotonicTime::now();
        *out = delay > Seconds { 0 } ? static_cast<uint64_t>(delay.microseconds()) : 0;
    }
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_rendering_update_ready(ScarletWebView* view, uint32_t* out)
{
    if (out)
        *out = 0;
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    *out = (view->loadState.needsRenderingUpdate || view->loadState.renderingUpdateDeferred) && !view->layerTree->isAwaitingCommit();
#else
    *out = view->loadState.needsRenderingUpdate;
#endif
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_needs_paint(ScarletWebView* view, uint32_t* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    RefPtr frameView = view->frame->view();
    *out = view->loadState.needsPaint || !view->generation || (frameView && frameView->needsLayout())
#if USE(COORDINATED_GRAPHICS)
        || view->layerTree->needsComposition()
#endif
        ;
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_pixels(ScarletWebView* view, SWVPixels* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    *out = { };
#if USE(SKIA)
    return SWV_UNSUPPORTED;
#else
    status = paint(*view);
    if (status != SWV_OK)
        return status;
    if (!view->surface || view->publishedPixels.empty())
        return SWV_EMPTY;
    auto stride = cairo_image_surface_get_stride(view->surface.get());
    auto* data = view->publishedPixels.data();
    if (!data || stride < static_cast<int>(view->width * 4))
        return SWV_FAILED;
    *out = { data, static_cast<size_t>(stride) * view->height, view->width, view->height, static_cast<uint32_t>(stride), 1, view->generation };
    return SWV_OK;
#endif
}

struct SWVCompositorOutput {
#if USE(COORDINATED_GRAPHICS)
    std::shared_ptr<ScarletLayerTree::Output> output;
    std::shared_ptr<ScarletScrollInput> scrollInput;
#endif
};
extern "C" int32_t scarlet_webview_compositor_output(ScarletWebView* view, SWVCompositorOutput** out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out) return SWV_INVALID_ARGUMENT;
    *out = nullptr;
#if USE(COORDINATED_GRAPHICS)
    *out = new SWVCompositorOutput { view->layerTree->output(), view->scrollInput };
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" void scarlet_webview_output_destroy(SWVCompositorOutput* output) { delete output; }
extern "C" int32_t scarlet_webview_output_acquire(SWVCompositorOutput* output, SWVGpuFrame* out, uint64_t* image, uint64_t* epoch, double* scale)
{
    if (!output || !out || !image || !epoch || !scale) return SWV_INVALID_ARGUMENT;
    *out = { -1, 0, 0, 0, 0 }; *image = *epoch = 0;
#if USE(COORDINATED_GRAPHICS)
    ScarletLayerTree::Output::Frame frame;
    auto status = output->output->acquire(frame);
    if (status) return status < 0 ? SWV_FAILED : SWV_EMPTY;
    *out = { frame.handle, frame.width, frame.height, 1, frame.generation };
    *image = frame.imageIdentifier; *epoch = frame.epoch; *scale = frame.scale;
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_output_damage(SWVCompositorOutput* output, uint64_t generation, uint32_t* rect)
{
    if (!output || !generation || !rect) return SWV_INVALID_ARGUMENT;
    std::fill_n(rect, 4, 0);
#if USE(COORDINATED_GRAPHICS)
    IntRect damage;
    if (output->output->frameDamage(generation, damage)) return SWV_STALE_REQUEST;
    rect[0] = damage.x(); rect[1] = damage.y();
    rect[2] = damage.width(); rect[3] = damage.height();
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_output_release(SWVCompositorOutput* output, uint64_t generation)
{
    if (!output || !generation) return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    return output->output->release(generation) ? SWV_STALE_REQUEST : SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_output_set_ready_callback(SWVCompositorOutput* output, void (*callback)(void*), void* context)
{
    if (!output) return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    std::function<void()> ready;
    if (callback) ready = [callback, context] { callback(context); };
    output->output->setReadyCallback(WTF::move(ready));
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_commit(ScarletWebView* view)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
#if USE(COORDINATED_GRAPHICS)
    return paintCoordinated(*view);
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_set_output_epoch(ScarletWebView* view, uint64_t epoch)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
#if USE(COORDINATED_GRAPHICS)
    view->layerTree->setOutputEpoch(epoch);
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_gpu_frame_state(ScarletWebView* view, uint32_t* out)
{
    if (out) *out = 0;
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out) return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    *out = view->layerTree->output()->state();
    if (!*out && view->layerTree->hasPendingComposition())
        *out = 1;
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_gpu_frame_capacity(ScarletWebView* view, uint32_t* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out) return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    *out = view->layerTree->output()->capacity();
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_gpu_frame(ScarletWebView* view, SWVGpuFrame* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out) return SWV_INVALID_ARGUMENT;
    *out = { -1, 0, 0, 0, 0 };
#if USE(COORDINATED_GRAPHICS)
    if (view->loadState.needsPaint || view->layerTree->needsComposition())
        paintCoordinated(*view);
    ScarletLayerTree::Output::Frame frame;
    auto result = view->layerTree->output()->acquire(frame);
    if (result) return result < 0 ? SWV_FAILED : SWV_EMPTY;
    *out = { frame.handle, frame.width, frame.height, 1, frame.generation };
    view->generation = frame.generation;
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_gpu_frame_image_id(ScarletWebView* view, uint64_t generation, uint64_t* out)
{
    if (out) *out = 0;
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out || !generation) return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    return view->layerTree->output()->imageIdentifier(generation, *out) ? SWV_STALE_REQUEST : SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_release_gpu_frame(ScarletWebView* view, uint64_t generation)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!generation) return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    return view->layerTree->output()->release(generation) ? SWV_STALE_REQUEST : SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}
extern "C" int32_t scarlet_webview_gpu_frame_readback(ScarletWebView* view, uint64_t generation, SWVPixels* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK) return status;
    if (!out || !generation) return SWV_INVALID_ARGUMENT;
    *out = { };
#if USE(COORDINATED_GRAPHICS)
    Vector<uint8_t> bytes;
    uint32_t width = 0, height = 0;
    auto result = view->layerTree->readback(generation, bytes, width, height);
    if (result) return result < 0 ? SWV_FAILED : SWV_STALE_REQUEST;
    view->publishedPixels.assign(bytes.begin(), bytes.end());
    *out = { view->publishedPixels.data(), view->publishedPixels.size(), width, height, width * 4, 1, generation };
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}

extern "C" int32_t scarlet_webview_state(ScarletWebView* view, SWVState* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    RefPtr document = view->frame->document();
    view->url = document ? toUTF8(document->url().string()) : std::string { };
    view->title = document ? toUTF8(document->title()) : std::string { };
    view->error = toUTF8(view->loadState.error);
    RefPtr frameView = view->frame->view();
    *out = { borrow(view->url), borrow(view->title), borrow(view->error), view->generation,
        scarlet_jsc_execution_entry_count(), view->loadState.loading,
        pendingScarletLiveRequests(*view->page), frameView ? frameView->scrollX() : 0, frameView ? frameView->scrollY() : 0,
        view->page->backForward().canGoBackOrForward(-1), view->page->backForward().canGoBackOrForward(1) };
    return SWV_OK;
}

// Installed only around diagnostic mouse dispatch. Observe WebCore's actual
// DOM event without changing propagation, cancelling it or inspecting content.
class ScarletInputTraceListener final : public EventListener {
public:
    ScarletInputTraceListener() : EventListener(CPPEventListenerType) { }

private:
    void handleEvent(ScriptExecutionContext&, Event& event) final
    {
        auto* mouse = dynamicDowncast<MouseEvent>(event);
        RefPtr node = dynamicDowncast<Node>(event.target());
        if (!mouse || !node)
            return;
        auto name = node->nodeName().utf8();
        auto type = event.type().string().utf8();
        auto* canvas = dynamicDowncast<HTMLCanvasElement>(*node);
        RefPtr rect = canvas ? canvas->getBoundingClientRect().ptr() : nullptr;
        std::array<char, 512> message;
        int length = std::snprintf(message.data(), message.size(), "SCARLET_WEBVIEW_DOM_MOUSE type=%s target=%s trusted=%u button=%d buttons=%u detail=%d client=%d,%d offset=%d,%d canvas=%u,%u rect=%d,%d,%d,%d\n",
            reinterpret_cast<const char*>(type.data()), reinterpret_cast<const char*>(name.data()), event.isTrusted(), mouse->button(), mouse->buttons(), mouse->detail(),
            static_cast<int>(mouse->clientX()), static_cast<int>(mouse->clientY()), static_cast<int>(mouse->offsetX()), static_cast<int>(mouse->offsetY()),
            canvas ? canvas->width() : 0, canvas ? canvas->height() : 0,
            rect ? static_cast<int>(rect->x()) : 0, rect ? static_cast<int>(rect->y()) : 0,
            rect ? static_cast<int>(rect->width()) : 0, rect ? static_cast<int>(rect->height()) : 0);
        if (length > 0)
            std::fwrite(message.data(), 1, std::min(static_cast<size_t>(length), message.size() - 1), stderr);
    }
};

extern "C" int32_t scarlet_webview_mouse(ScarletWebView* view, const SWVMouseEvent* input, uint32_t* handled)
{
    if (handled) *handled = 0;
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!input || !handled || input->kind > SWV_MOUSE_UP || input->button > SWV_BUTTON_RIGHT
        || !validModifiers(input->modifiers) || input->click_count > 3 || !std::isfinite(input->x) || !std::isfinite(input->y)
        || !std::isfinite(input->global_x) || !std::isfinite(input->global_y)
        || std::abs(input->x) > 1000000 || std::abs(input->y) > 1000000
        || std::abs(input->global_x) > 1000000 || std::abs(input->global_y) > 1000000
        || (input->kind != SWV_MOUSE_MOVE && (input->button == SWV_BUTTON_NONE || !input->click_count)))
        return SWV_INVALID_ARGUMENT;
    constexpr MouseButton buttons[] = { MouseButton::None, MouseButton::Left, MouseButton::Middle, MouseButton::Right };
    constexpr PlatformEvent::Type types[] = { PlatformEvent::Type::MouseMoved, PlatformEvent::Type::MousePressed, PlatformEvent::Type::MouseReleased };
    auto position = DoublePoint { input->x / view->scale, input->y / view->scale };
    auto delta = view->hasMousePosition
        ? DoublePoint { position.x() - view->previousMousePosition.x(), position.y() - view->previousMousePosition.y() }
        : DoublePoint { };
    view->previousMousePosition = position;
    view->hasMousePosition = true;
    constexpr unsigned short buttonMasks[] = { 0, 1, 4, 2 };
    if (input->kind == SWV_MOUSE_DOWN)
        view->pressedButtons |= buttonMasks[input->button];
    else if (input->kind == SWV_MOUSE_UP)
        view->pressedButtons &= ~buttonMasks[input->button];
    PlatformMouseEvent event { position,
        DoublePoint { input->global_x / view->scale, input->global_y / view->scale }, buttons[input->button], types[input->kind],
        static_cast<int>(input->click_count), modifiers(input->modifiers), MonotonicTime::now(), 0, SyntheticClickType::NoTap, MouseEventInputSource::UserDriven,
        mousePointerID, delta };
    event.setButtons(view->pressedButtons);
    // Hover/selection/DOM changes invalidate through ChromeClient. Pointer
    // input must use Page's coalescing scheduler rather than force animation
    // callbacks and the complete rendering lifecycle on every mouse sample.
    auto& handler = view->frame->eventHandler();
    static const bool traceInput = std::getenv("SCARLET_WEBVIEW_INPUT_TRACE");
    RefPtr<Document> traceDocument;
    RefPtr<ScarletInputTraceListener> traceListener;
    if (traceInput && input->kind != SWV_MOUSE_MOVE && view->frame->view()) {
        auto hit = handler.hitTestResultAtPoint(LayoutPoint { view->frame->view()->windowToContents(position) },
            { HitTestRequest::Type::ReadOnly, HitTestRequest::Type::AllowChildFrameContent });
        if (RefPtr node = hit.innerNode()) {
            traceDocument = &node->document();
            traceListener = adoptRef(*new ScarletInputTraceListener);
            for (auto& type : { eventNames().mousedownEvent, eventNames().mouseupEvent, eventNames().clickEvent })
                traceDocument->addEventListener(type, Ref { *traceListener }, { { true }, true, false, nullptr, true });
        }
    }
    auto result = input->kind == SWV_MOUSE_MOVE ? handler.mouseMoved(event)
        : input->kind == SWV_MOUSE_DOWN ? handler.handleMousePressEvent(event) : handler.handleMouseReleaseEvent(event);
    if (traceDocument) {
        for (auto& type : { eventNames().mousedownEvent, eventNames().mouseupEvent, eventNames().clickEvent })
            traceDocument->removeEventListener(type, *traceListener, { true });
    }
    view->page->scheduleRenderingUpdate({ RenderingUpdateStep::LayerFlush });
    *handled = result.wasHandled();
    if (traceInput && input->kind != SWV_MOUSE_MOVE && view->frame->view()) {
        auto hit = handler.hitTestResultAtPoint(LayoutPoint { view->frame->view()->windowToContents(position) },
            { HitTestRequest::Type::ReadOnly, HitTestRequest::Type::AllowChildFrameContent });
        RefPtr node = hit.innerNode();
        auto name = (node ? node->nodeName() : "none"_s).utf8();
        auto* document = node ? &node->document() : nullptr;
        // Only event routing metadata: never form values, node IDs, URLs or text.
        std::array<char, 512> message;
        int length = std::snprintf(message.data(), message.size(), "SCARLET_WEBVIEW_MOUSE kind=%s x=%d y=%d buttons=%u handled=%u target=%s subframe=%u click_listener=%u pointer_listener=%u document_click_listener=%u\n",
            input->kind == SWV_MOUSE_DOWN ? "down" : "up", static_cast<int>(position.x()), static_cast<int>(position.y()), view->pressedButtons, *handled,
            reinterpret_cast<const char*>(name.data()), document && document->frame() != view->frame.get(),
            node && node->hasEventListeners(eventNames().clickEvent),
            node && node->hasEventListeners(eventNames().pointerdownEvent),
            document && document->hasEventListeners(eventNames().clickEvent));
        if (length > 0)
            std::fwrite(message.data(), 1, std::min(static_cast<size_t>(length), message.size() - 1), stderr);
    }
    return result.remoteUserInputEventData() ? SWV_UNSUPPORTED : SWV_OK;
}

namespace {
class ScarletWheelEvent final : public PlatformWheelEvent {
public:
    ScarletWheelEvent(const SWVWheelEvent& input, double scale)
    {
        m_type = Type::Wheel;
        m_modifiers = ::modifiers(input.modifiers);
        m_timestamp = MonotonicTime::now();
        m_position = { static_cast<int>(std::round(input.x / scale)), static_cast<int>(std::round(input.y / scale)) };
        m_globalPosition = { static_cast<int>(std::round(input.global_x / scale)), static_cast<int>(std::round(input.global_y / scale)) };
        m_deltaX = input.delta_x / scale;
        m_deltaY = input.delta_y / scale;
        m_wheelTicksX = m_deltaX / 40;
        m_wheelTicksY = m_deltaY / 40;
        m_hasPreciseScrollingDeltas = true;
    }
};
}

extern "C" int32_t scarlet_webview_output_wheel(SWVCompositorOutput* output, const SWVWheelEvent* input, uint64_t epoch, uint32_t width, uint32_t height, double scale)
{
    if (!output || !input || !validModifiers(input->modifiers) || !std::isfinite(input->x) || !std::isfinite(input->y)
        || !std::isfinite(input->delta_x) || !std::isfinite(input->delta_y)
        || !std::isfinite(input->global_x) || !std::isfinite(input->global_y)
        || std::abs(input->x) > 1000000 || std::abs(input->y) > 1000000
        || std::abs(input->global_x) > 1000000 || std::abs(input->global_y) > 1000000
        || std::abs(input->delta_x) > 1000000 || std::abs(input->delta_y) > 1000000
        || !width || !height || width > INT_MAX || height > INT_MAX || !std::isfinite(scale) || scale <= 0)
        return SWV_INVALID_ARGUMENT;
#if USE(COORDINATED_GRAPHICS)
    return output->scrollInput->dispatch(ScarletWheelEvent { *input, 1 }, epoch,
        { static_cast<int>(width), static_cast<int>(height) }, scale) ? SWV_OK : SWV_STALE_REQUEST;
#else
    return SWV_UNSUPPORTED;
#endif
}

extern "C" int32_t scarlet_webview_wheel(ScarletWebView* view, const SWVWheelEvent* input, uint32_t* handled)
{
    if (handled) *handled = 0;
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!input || !handled || !validModifiers(input->modifiers) || !std::isfinite(input->x) || !std::isfinite(input->y)
        || !std::isfinite(input->delta_x) || !std::isfinite(input->delta_y)
        || !std::isfinite(input->global_x) || !std::isfinite(input->global_y)
        || std::abs(input->global_x) > 1000000 || std::abs(input->global_y) > 1000000
        || std::abs(input->x) > 1000000 || std::abs(input->y) > 1000000
        || std::abs(input->delta_x) > 1000000 || std::abs(input->delta_y) > 1000000)
        return SWV_INVALID_ARGUMENT;
    ScarletWheelEvent event { *input, view->scale };
    view->loadState.needsPaint = true;
    auto result = view->frame->eventHandler().handleWheelEvent(event,
        { WheelEventProcessingSteps::SynchronousScrolling, WheelEventProcessingSteps::BlockingDOMEventDispatch });
    *handled = result.first.wasHandled();
    return result.first.remoteUserInputEventData() ? SWV_UNSUPPORTED : SWV_OK;
}

extern "C" int32_t scarlet_webview_key(ScarletWebView* view, const SWVKeyEvent* input, uint32_t* handled)
{
    if (handled) *handled = 0;
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!input || !handled || input->kind > SWV_KEY_CHAR || !validModifiers(input->modifiers)
        || input->auto_repeat > 1 || input->windows_virtual_key > 65535)
        return SWV_INVALID_ARGUMENT;
    for (auto bytes : { input->text, input->unmodified_text, input->key, input->code, input->key_identifier }) {
        if (!validBytes(bytes, 65536) || fromBytes(bytes).isNull())
            return SWV_INVALID_ARGUMENT;
    }
    constexpr PlatformEvent::Type types[] = { PlatformEvent::Type::RawKeyDown, PlatformEvent::Type::KeyUp, PlatformEvent::Type::Char };
    PlatformKeyboardEvent event { types[input->kind], fromBytes(input->text), fromBytes(input->unmodified_text),
        fromBytes(input->key), fromBytes(input->code), fromBytes(input->key_identifier), static_cast<int>(input->windows_virtual_key),
        !!input->auto_repeat, false, false, modifiers(input->modifiers), MonotonicTime::now() };
    PlatformKeyboardEvent::setCurrentModifierState(modifiers(input->modifiers));
    view->loadState.needsRenderingUpdate = true;
    *handled = view->frame->eventHandler().keyEvent(event);
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_poll_request(ScarletWebView* view, SWVRequest* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    *out = { };
    return pollScarletLiveRequest(*view->page, *out);
}

extern "C" int32_t scarlet_webview_complete_request(ScarletWebView* view, const SWVResponse* response)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!response)
        return SWV_INVALID_ARGUMENT;
#if USE(SKIA)
    ProfileOperation profile(*view, ProfileOperation::Kind::CompleteRequest);
#endif
    auto result = completeScarletLiveRequest(*view->page, *response);
    if (result == SWV_OK || result == SWV_FAILED)
        view->loadState.needsRenderingUpdate = true;
    return result;
}

extern "C" int32_t scarlet_webview_start_response(ScarletWebView* view, const SWVResponse* response)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!response || response->transport_error || response->body.length)
        return SWV_INVALID_ARGUMENT;
#if USE(SKIA)
    ProfileOperation profile(*view, ProfileOperation::Kind::CompleteRequest);
#endif
    auto result = startScarletLiveResponse(*view->page, *response);
    if (result == SWV_OK || result == SWV_FAILED)
        view->loadState.needsRenderingUpdate = true;
    return result;
}

extern "C" int32_t scarlet_webview_append_response(ScarletWebView* view, uint64_t id, SWVBytes bytes, uint32_t finished)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (finished > 1)
        return SWV_INVALID_ARGUMENT;
#if USE(SKIA)
    ProfileOperation profile(*view, ProfileOperation::Kind::CompleteRequest);
#endif
    auto result = appendScarletLiveResponse(*view->page, id, bytes, finished);
    if (result == SWV_OK || result == SWV_FAILED)
        view->loadState.needsRenderingUpdate = true;
    return result;
}

#if ENABLE(VIDEO)
static void reportMediaProfile(ScarletWebView& view, HTMLVideoElement& video, uint32_t index)
{
    auto& profile = view.mediaProfile;
    if (!profile.enabled)
        return;
    auto now = MonotonicTime::now();
    auto currentSrc = video.currentSrc().string();
    auto src = video.getURLAttribute(HTMLNames::srcAttr).string();
    RefPtr error = video.error();
    unsigned errorCode = error ? static_cast<unsigned>(error->code()) : 0;
    String errorMessage = error ? error->message() : String { };
    bool changed = !profile.reported || profile.index != index || profile.currentSrc != currentSrc
        || profile.src != src || profile.errorCode != errorCode || profile.errorMessage != errorMessage;
    if (!changed && (now - profile.lastReport).seconds() < 5.0)
        return;
    profile.reported = true;
    profile.index = index;
    profile.lastReport = now;
    profile.currentSrc = currentSrc;
    profile.src = src;
    profile.errorCode = errorCode;
    profile.errorMessage = errorMessage;

    auto state = JSON::Object::create();
    state->setDouble("index"_s, index);
    state->setString("pageUrl"_s, video.document().url().string());
    state->setString("currentSrc"_s, currentSrc);
    state->setString("src"_s, src);
    if (error) {
        auto details = JSON::Object::create();
        details->setInteger("code"_s, static_cast<int>(errorCode));
        details->setString("message"_s, errorMessage);
        state->setObject("error"_s, WTF::move(details));
    } else
        state->setValue("error"_s, JSON::Value::null());
    auto buffered = JSON::Array::create();
    auto ranges = video.buffered();
    for (unsigned i = 0; i < ranges->length(); ++i) {
        auto range = JSON::Array::create();
        range->pushDouble(ranges->ranges().start(i).toDouble());
        range->pushDouble(ranges->ranges().end(i).toDouble());
        buffered->pushArray(WTF::move(range));
    }
    state->setArray("buffered"_s, WTF::move(buffered));
    state->setBoolean("paused"_s, video.paused());
    state->setBoolean("ended"_s, video.ended());
    state->setBoolean("seeking"_s, video.seeking());
    state->setInteger("networkState"_s, static_cast<int>(video.networkState()));
    state->setInteger("readyState"_s, static_cast<int>(video.readyState()));
    state->setDouble("playbackRate"_s, video.playbackRate());
    state->setDouble("currentTime"_s, video.currentTime());
    state->setDouble("duration"_s, video.duration());
    auto json = state->toJSONString().utf8();
    std::fprintf(stderr, "SCARLET_WEBVIEW_PROFILE stage=video-state view=%p data=%s\n",
        static_cast<void*>(&view), reinterpret_cast<const char*>(json.data()));
}
#endif

extern "C" int32_t scarlet_webview_media_statistics(ScarletWebView* view, uint32_t index, ScarletWebViewMediaStatistics* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    *out = { };
#if ENABLE(VIDEO)
    RefPtr video = mediaElementAt(*view, index, out->video_count);
    if (!out->video_count)
        return SWV_EMPTY;
    if (!video)
        return SWV_INVALID_ARGUMENT;
    reportMediaProfile(*view, *video, index);
    collectMediaCounters(*video, *out);
    auto rectangle = video->getBoundingClientRect();
    out->rect_x = rectangle->x();
    out->rect_y = rectangle->y();
    out->rect_width = rectangle->width();
    out->rect_height = rectangle->height();
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}

extern "C" int32_t scarlet_webview_compositing_statistics(ScarletWebView* view, SWVCompositingStatistics* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    *out = { };
#if USE(COORDINATED_GRAPHICS)
    auto statistics = view->layerTree->tilePaintStatistics();
    out->tile_paints = statistics.paints;
    out->tile_pixels = statistics.pixels;
    out->enabled = 1;
    return SWV_OK;
#else
    return SWV_UNSUPPORTED;
#endif
}

extern "C" int32_t scarlet_webview_paint_statistics(ScarletWebView* view, SWVPaintStatistics* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out)
        return SWV_INVALID_ARGUMENT;
    *out = view->paintStatistics;
#if USE(COORDINATED_GRAPHICS)
    auto statistics = view->layerTree->output()->statistics();
    out->paints = statistics.paints;
    out->painted_pixels = statistics.pixels;
#endif
    return SWV_OK;
}

extern "C" int32_t scarlet_webview_text_content(ScarletWebView* view, SWVBytes id, SWVBytes* out)
{
    auto status = viewStatus(view);
    if (status != SWV_OK)
        return status;
    if (!out || !validBytes(id, 1024))
        return SWV_INVALID_ARGUMENT;
    *out = { };
    auto identifier = fromBytes(id);
    if (identifier.isNull())
        return SWV_INVALID_ARGUMENT;
    RefPtr document = view->frame->document();
    if (!document)
        return SWV_EMPTY;
    auto element = document->getElementById(identifier);
    if (!element)
        return SWV_EMPTY;
    view->inspectedText = toUTF8(element->textContent());
    *out = borrow(view->inspectedText);
    return SWV_OK;
}
