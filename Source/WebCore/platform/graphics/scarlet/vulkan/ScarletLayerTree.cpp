/*
 * Copyright (C) 2026 Scarlet contributors.
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include "config.h"
#include "ScarletLayerTree.h"
#if PLATFORM(SCARLET) && USE(COORDINATED_GRAPHICS)
#include "CoordinatedImageBackingStore.h"
#include "GraphicsLayerCoordinated.h"
#include "LocalFrameView.h"
#include "NativeImage.h"
#include "PlatformDisplay.h"
#include "ScarletSkiaVulkan.h"
#include "SkiaCompositingLayer.h"
#include "SkiaPaintingEngine.h"
#include "TransformationMatrix.h"
#include <skia/core/SkCanvas.h>
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkSurface.h>
#include <skia/gpu/ganesh/GrDirectContext.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <wtf/Deque.h>
#include <wtf/MainThread.h>
#include <wtf/text/WTFString.h>
namespace WebCore {
using namespace WTF::StringLiterals;
static constexpr Seconds frameInterval { 1.0 / 60 };
static constexpr Seconds completionPollInterval { 0.001 };
// A second frame keeps the GPU busy while the first one's completion travels
// back. More would only add latency.
static constexpr unsigned maximumFramesInFlight = 2;
ScarletLayerTree::Output::~Output()
{
    for (auto& slot : slots)
        if (slot.frame.handle >= 0) close(slot.frame.handle);
}
void ScarletLayerTree::Output::notify()
{
    std::lock_guard lock(mutex);
    if (live && wake) wake();
}
void ScarletLayerTree::Output::setReadyCallback(std::function<void()>&& callback)
{
    std::lock_guard lock(readyMutex);
    ready = WTF::move(callback);
}
int ScarletLayerTree::Output::acquire(Frame& out)
{
    std::lock_guard lock(mutex);
    if (failed) return -1;
    if (!live) return 1;
    Slot* latest = nullptr;
    for (auto& slot : slots)
        if (slot.ready && (!latest || slot.frame.generation > latest->frame.generation))
            latest = &slot;
    if (!latest) return 1;
    int handle = dup(latest->frame.handle);
    if (handle < 0) return -1;
    out = latest->frame;
    out.handle = handle;
    out.damage = unacquiredDamage;
    latest->frame.damage = unacquiredDamage;
    unacquiredDamage = { };
    latest->ready = false;
    latest->leased = true;
    return 0;
}
int ScarletLayerTree::Output::release(uint64_t generation)
{
    std::lock_guard lock(mutex);
    for (auto& slot : slots) {
        if (slot.leased && slot.frame.generation == generation) {
            slot.leased = false;
            if (wake) wake();
            return 0;
        }
    }
    return 1;
}
int ScarletLayerTree::Output::imageIdentifier(uint64_t generation, uint64_t& out)
{
    std::lock_guard lock(mutex);
    for (const auto& slot : slots)
        if (slot.leased && slot.frame.generation == generation) {
            out = slot.frame.imageIdentifier;
            return 0;
        }
    return 1;
}
int ScarletLayerTree::Output::frameDamage(uint64_t generation, IntRect& out)
{
    std::lock_guard lock(mutex);
    for (const auto& slot : slots)
        if (slot.leased && slot.frame.generation == generation) {
            out = slot.frame.damage;
            return 0;
        }
    return 1;
}
unsigned ScarletLayerTree::Output::state() const
{
    std::lock_guard lock(mutex);
    for (const auto& slot : slots) if (slot.ready) return 2;
    return pending ? 1 : 0;
}
unsigned ScarletLayerTree::Output::capacity() const
{
    std::lock_guard lock(mutex);
    if (!live || failed) return 0;
    unsigned n = 0;
    for (const auto& slot : slots) n += !slot.leased && !slot.reserved;
    return n;
}
uint64_t ScarletLayerTree::Output::generation() const
{
    std::lock_guard lock(mutex);
    return nextGeneration;
}
ScarletLayerTree::Output::Statistics ScarletLayerTree::Output::statistics() const
{
    std::lock_guard lock(mutex);
    return counters;
}
// Where a frame's latency goes between the owner's flush and its completed
// image. Every stage is wall time, so waiting for another thread is visible.
struct ScarletLayerTree::Profile {
    enum Stage : unsigned { TilePainting, WaitForCompositor, Commit, Paint, Submit, Gpu, StageCount };
    static constexpr std::array<const char*, StageCount> names { "tiles", "wait", "commit", "paint", "submit", "gpu" };
    static bool isEnabled()
    {
        static const bool enabled = [] {
            const char* value = std::getenv("SCARLET_WEBVIEW_PROFILE");
            return value && *value && *value != '0';
        }();
        return enabled;
    }
    void add(Stage stage, Seconds duration)
    {
        auto value = std::max(duration, 0_s);
        total[stage] += value;
        worst[stage] = std::max(worst[stage], value);
        ++count[stage];
    }
    void report(MonotonicTime now)
    {
        if (now - started < 1_s) return;
        std::array<char, 512> line;
        int used = std::snprintf(line.data(), line.size(), "SCARLET_COMPOSITOR_PROFILE period_us=%lld", static_cast<long long>((now - started).microseconds()));
        for (unsigned i = 0; i < StageCount && used > 0 && static_cast<size_t>(used) < line.size(); ++i)
            used += std::snprintf(line.data() + used, line.size() - used, " %s=%u/%lld/%lld", names[i], count[i], static_cast<long long>(total[i].microseconds()), static_cast<long long>(worst[i].microseconds()));
        std::fprintf(stderr, "%s\n", line.data());
        *this = { };
        started = now;
    }
    std::array<Seconds, StageCount> total { }, worst { };
    std::array<unsigned, StageCount> count { };
    MonotonicTime started;
};
struct ScarletLayerTree::Scene {
    Ref<SkiaCompositingLayer> root { SkiaCompositingLayer::create() };
    Vector<Ref<CoordinatedPlatformLayer>> layers;
    struct Slot {
        std::unique_ptr<ScarletSkiaVulkan::Surface> surface;
        std::optional<Damage> damage;
        IntSize size;
    };
    // A submitted frame. It keeps the identity of the scene it shows, which
    // may be replaced before the GPU has finished.
    struct Frame {
        std::unique_ptr<ScarletSkiaVulkan::Submission> submission;
        Vector<Function<void(MonotonicTime)>> callbacks;
        IntRect presentationDamage;
        MonotonicTime submittedAt;
        double scale { 1 };
        uint64_t epoch { 0 }, paintedPixels { 0 };
        unsigned slot { 0 };
        bool obsolete { false };
    };
    std::array<Slot, Output::slotCount> slots;
    Deque<Frame> framesInFlight; // In submission order.
    // Collecting damage consumes it. This is what was collected while no slot
    // was free, and which no submitted frame shows yet.
    std::optional<Damage> unsubmittedDamage;
    IntSize size;
    double scale { 1 };
    uint64_t epoch { 0 }, imageIdentifier { 0 };
    // Whether a frame of this size, scale and epoch was submitted, so later
    // ones only need to redraw and present what changed.
    bool animations { false }, hasSubmitted { false };
};
std::unique_ptr<ScarletLayerTree> ScarletLayerTree::create(Function<void()>&& schedule)
{
    RELEASE_ASSERT(isMainThread());
    auto tree = std::unique_ptr<ScarletLayerTree>(new ScarletLayerTree(WTF::move(schedule)));
    return tree->m_paintingEngine ? WTF::move(tree) : nullptr;
}
ScarletLayerTree::ScarletLayerTree(Function<void()>&& schedule)
    : m_scheduleRenderingUpdate(WTF::move(schedule))
    , m_ownerRunLoop(RunLoop::currentSingleton())
    , m_workQueue(WorkQueue::create("org.webkit.ScarletCompositor"_s))
    , m_timer(m_workQueue->runLoop(), "ScarletCompositor::Render"_s, [this] { render(); })
{
    sk_sp<GrContextThreadSafeProxy> proxy;
    m_workQueue->dispatchSync([&] {
        auto& display = PlatformDisplay::sharedDisplay();
        if (!display.prepareSkiaContext()) return;
        proxy = display.skiaGrContext()->threadSafeProxy();
        m_maxTextureSize = display.skiaGrContext()->maxTextureSize();
        m_scene = std::make_unique<Scene>();
        if (Profile::isEnabled()) {
            m_profile = std::make_unique<Profile>();
            m_profile->started = MonotonicTime::now();
        }
        m_scene->root->setAnchorPoint({ 0, 0, 0 });
        m_scene->root->setMasksToBounds(true);
        m_scene->root->setDamagePropagationEnabled(true);

    });
    if (proxy) m_paintingEngine = SkiaPaintingEngine::create(WTF::move(proxy));
    m_output->wake = [this, weak = std::weak_ptr<Output>(m_output), queue = m_workQueue.copyRef()] {
        if (m_wakeQueued.exchange(true)) return;
        queue->dispatch([this, weak] {
            if (auto output = weak.lock()) {
                std::lock_guard lock(output->mutex);
                if (output->live) {
                    m_wakeQueued = false;
                    if (m_detached) return;
                    // A display tick that keeps scrolling alive may be a whole
                    // interval away. New work only waits for its frame boundary.
                    auto delay = std::max(m_nextFrame - MonotonicTime::now(), 0_s);
                    if (!m_timer.isActive() || m_timer.secondsUntilFire() > delay)
                        m_timer.startOneShot(delay);
                }
            }
        });
    };
}
ScarletLayerTree::~ScarletLayerTree()
{
    detach();
    // Page/media destruction has joined its display consumers. Retire Ganesh
    // on its own run loop before the embedding destroys the Page-owner context.
    // Promise image releases queued to that owner can then be drained by its
    // normal shutdown cycle, rather than racing a later work-queue thread exit.
    m_workQueue->dispatchSync([] { PlatformDisplay::destroySharedDisplay(); });
}
void ScarletLayerTree::assertIsOwner() const
{
    RELEASE_ASSERT(isMainThread() && &RunLoop::currentSingleton() == &m_ownerRunLoop);
}
Ref<GraphicsLayer> ScarletLayerTree::createGraphicsLayer(GraphicsLayer::Type type, GraphicsLayerClient& client)
{
    assertIsOwner();
    RELEASE_ASSERT(!m_detached);
    return adoptRef(*new GraphicsLayerCoordinated(type, client, CoordinatedPlatformLayer::create(*this)));
}
Vector<Ref<CoordinatedPlatformLayer>> ScarletLayerTree::layersSnapshot() const
{
    Vector<Ref<CoordinatedPlatformLayer>> result;
    for (const auto& layer : m_layers) result.append(layer.copyRef());
    return result;
}
void ScarletLayerTree::setScrollingTree(Ref<ScrollingTreeCoordinated>&& tree)
{
    assertIsOwner();
    m_scrollInput->setTree(tree.copyRef());
    m_workQueue->dispatchSync([&] { m_scrollingTree = WTF::move(tree); });
}
void ScarletLayerTree::setRootLayer(GraphicsLayer* layer)
{
    assertIsOwner();
    if (m_detached) { RELEASE_ASSERT(!layer); return; }
    RELEASE_ASSERT(!layer || is<GraphicsLayerCoordinated>(*layer));
    if (m_rootLayer == layer) return;
    m_rootLayer = layer;
    notifyCompositionRequired();
}
void ScarletLayerTree::setOverlayLayer(GraphicsLayer* layer)
{
    assertIsOwner();
    if (m_detached) { RELEASE_ASSERT(!layer); return; }
    m_overlayLayer = layer;
    notifyCompositionRequired();
}
void ScarletLayerTree::setViewport(const IntSize& size, float scale, const IntSize& deviceSize)
{
    m_scrollInput->setViewport(deviceSize, scale);
    assertIsOwner();
    RELEASE_ASSERT(std::isfinite(scale) && scale > 0 && !size.isEmpty());
    if (m_cssViewport == size && m_deviceScale == scale && m_deviceViewport == deviceSize) return;
    {
        std::lock_guard lock(m_commitMutex);
        m_cssViewport = size;
        m_deviceViewport = deviceSize;
        m_deviceScale = scale;
        // A scene that was laid out for the previous size must not be shown at the
        // new one, nor hold back the owner's next update, which replaces it.
        m_commitPending = false;
        m_pendingLayers.clear();
        m_pendingRoots.clear();
    }
    // Neither may the retained scene, which animations and scrolling keep
    // composing. Without a size it rests until the next commit provides one.
    m_workQueue->dispatchSync([this] {
        if (m_scene) m_scene->size = { };
    });
    discardOutput();
    notifyCompositionRequired();
}
void ScarletLayerTree::setOutputEpoch(uint64_t epoch)
{
    m_scrollInput->setEpoch(epoch);
    assertIsOwner();
    std::lock_guard lock(m_commitMutex);
    m_epoch = epoch;
    // A snapshot committed for the previous navigation keeps its old tag.
    // Only a later Page flush may attach the new navigation's output epoch.
    m_commitPending = false;
    m_pendingLayers.clear();
    m_pendingRoots.clear();
}
void ScarletLayerTree::discardOutput()
{
    assertIsOwner();
    m_workQueue->dispatchSync([this] {
        if (!m_scene) return;
        m_scene->framesInFlight.clear();
        m_scene->hasSubmitted = false;
        m_scene->unsubmittedDamage.reset();
        for (auto& slot : m_scene->slots) slot.damage.reset();
        std::lock_guard lock(m_output->mutex);
        m_output->pending = false;
        for (auto& slot : m_output->slots) { slot.ready = false; slot.reserved = false; }
    });
}
void ScarletLayerTree::attachLayer(CoordinatedPlatformLayer& layer)
{
    assertIsOwner();
    layer.setDamagePropagationEnabled(true);
    m_layers.add(Ref { layer });
}
void ScarletLayerTree::detachLayer(CoordinatedPlatformLayer& layer)
{
    assertIsOwner();
    // Keep removed targets alive until the compositor reaches a safe boundary.
    { std::lock_guard lock(m_commitMutex); m_removedLayers.append(Ref { layer }); }
    m_layers.remove(layer);
    if (!m_detached) notifyCompositionRequired();
}
Ref<CoordinatedImageBackingStore> ScarletLayerTree::imageBackingStore(Ref<NativeImage>&& image)
{
    assertIsOwner();
    auto imageID = image->uniqueID();
    auto result = m_imageBackingStores.ensure(imageID, [&] {
        return CoordinatedImageBackingStore::create(WTF::move(image), m_paintingEngine->threadSafeGrContext());
    });
    return result.iterator->value;
}
bool ScarletLayerTree::needsComposition() const
{
    if (m_detached) return false;
    if (m_ownerCommitRequired) return true;
    // Incremental visible-tile creation can need another owner flush. The
    // compositor never reads the GraphicsLayer-owned layer collection.
    if (isMainThread()) {
        for (const auto& layer : m_layers)
            if (layer->hasPendingTilesCreation()) return true;
    }
    return false;
}
bool ScarletLayerTree::hasPendingComposition() const
{
    if (m_compositionRequired || m_pendingTiles) return true;
    std::lock_guard lock(m_commitMutex);
    return m_commitPending;
}
bool ScarletLayerTree::isAwaitingCommit() const
{
    if (m_detached) return false;
    {
        // A failed output never commits again; its error must still surface.
        std::lock_guard lock(m_output->mutex);
        if (m_output->failed) return false;
    }
    std::lock_guard lock(m_commitMutex);
    return m_commitPending;
}
void ScarletLayerTree::notifyCompositionRequired()
{
    if (m_detached) return;
    m_compositionRequired = true;
    if (!isMainThread()) return; // Scroll positions do not require a DOM flush.
    assertIsOwner();
    m_ownerCommitRequired = true;
    m_scheduleRenderingUpdate();
}
void ScarletLayerTree::requestComposition(CompositionReason reason)
{
    if (m_detached) return;
    m_compositionRequired = true;
    if (reason == CompositionReason::RenderingUpdate && isMainThread()) {
        m_ownerCommitRequired = true;
        m_scheduleRenderingUpdate();
    }
    m_output->notify();
}
void ScarletLayerTree::willPaintTile() { assertIsOwner(); ++m_pendingTiles; }
void ScarletLayerTree::didPaintTile()
{
    Locker locker { m_paintingLock };
    finishPaintingTile();
}
void ScarletLayerTree::finishPaintingTile()
{
    RELEASE_ASSERT(m_pendingTiles);
    // Only the last tile can unblock a commit. Waking the compositor for the
    // others would walk the retained scene again just to find it unchanged.
    if (m_pendingTiles.fetch_sub(1, std::memory_order_release) != 1) return;
    if (Profile::isEnabled()) m_tilesPaintedAt = MonotonicTime::now().secondsSinceEpoch().value();
    m_compositionRequired = true;
    m_output->notify();
    m_paintingCondition.notifyAll();
}
void ScarletLayerTree::didPaintTile(const IntRect& rect)
{
    Locker locker { m_paintingLock };
    ++m_tilePaintStatistics.paints;
    if (!rect.isEmpty()) m_tilePaintStatistics.pixels += static_cast<uint64_t>(rect.width()) * rect.height();
    finishPaintingTile();
}
ScarletLayerTree::TilePaintStatistics ScarletLayerTree::tilePaintStatistics() const
{
    Locker locker { m_paintingLock };
    return m_tilePaintStatistics;
}
void ScarletLayerTree::waitUntilPaintingComplete()
{
    for (const auto& layer : layersSnapshot()) layer->waitUntilPaintingComplete();
    Locker locker { m_paintingLock };
    m_paintingCondition.wait(m_paintingLock, [this] { return !m_pendingTiles.load(std::memory_order_acquire); });
}
bool ScarletLayerTree::flush(LocalFrameView& frameView)
{
    assertIsOwner();
    if (m_detached || frameView.needsLayout()) return false;
    auto layers = layersSnapshot();
    {
        std::lock_guard positionLock(m_positionMutex);
        // Apply a complete scrolling-tree position update as one group, so
        // fixed/sticky children cannot land in a different scroll generation.
        if (m_scrollingTree) {
            Locker treeLock { m_scrollingTree->treeLock() };
            for (const auto& layer : layers) layer->flushPendingState();
        } else {
            for (const auto& layer : layers) layer->flushPendingState();
        }
    }
    // Match LayerTreeHost: share native-image uploads across layers and eject
    // stores as soon as this map is their only remaining owner.
    m_imageBackingStores.removeIf([](auto& entry) { return entry.value->hasOneRef(); });
    Vector<Ref<CoordinatedPlatformLayer>> roots;
    if (m_rootLayer) roots.append(downcast<GraphicsLayerCoordinated>(*m_rootLayer).coordinatedPlatformLayer());
    if (m_overlayLayer) roots.append(downcast<GraphicsLayerCoordinated>(*m_overlayLayer).coordinatedPlatformLayer());
    {
        std::lock_guard lock(m_commitMutex);
        m_pendingLayers = WTF::move(layers);
        m_pendingRoots = WTF::move(roots);
        m_commitPending = true;
        if (Profile::isEnabled()) m_flushedAt = MonotonicTime::now();
    }
    m_compositionRequired = true;
    m_ownerCommitRequired = false;
    m_output->notify();
    return true;
}
void ScarletLayerTree::flushScrollPositions(const Vector<Ref<CoordinatedPlatformLayer>>& layers, const OptionSet<CompositionReason>& reasons)
{
    std::lock_guard positionLock(m_positionMutex);
    if (m_scrollingTree) {
        Locker treeLock { m_scrollingTree->treeLock() };
        // Consume only scroll-thread writes here. Ordinary GraphicsLayer
        // positions are committed by the Page with the matching layout state.
        for (const auto& layer : layers) layer->flushPendingState(true);
        for (const auto& layer : layers) layer->flushPositionChanges(reasons);
    } else {
        for (const auto& layer : layers) layer->flushPositionChanges(reasons);
    }
}
bool ScarletLayerTree::commit()
{
    // A tile worker publishes complete recordings atomically. While it paints,
    // retain the previous scene and continue video/animation-only composition.
    // The owner starts no further recording until this one has been taken.
    if (m_pendingTiles.load(std::memory_order_acquire)) return false;
    Vector<Ref<CoordinatedPlatformLayer>> layers, roots, removed;
    IntSize cssViewport, deviceViewport;
    MonotonicTime profileStart;
    float deviceScale;
    uint64_t epoch;
    {
        std::lock_guard lock(m_commitMutex);
        if (!m_commitPending) return false;
        { std::lock_guard outputLock(m_output->mutex); m_output->pending = true; }
        layers = WTF::move(m_pendingLayers);
        roots = WTF::move(m_pendingRoots);
        removed = WTF::move(m_removedLayers);
        cssViewport = m_cssViewport;
        deviceViewport = m_deviceViewport;
        deviceScale = m_deviceScale;
        epoch = m_epoch;
        m_commitPending = false;
        if (m_profile) {
            profileStart = MonotonicTime::now();
            auto painted = std::max(m_flushedAt, MonotonicTime::fromRawSeconds(m_tilesPaintedAt.load()));
            m_profile->add(Profile::TilePainting, painted - m_flushedAt);
            m_profile->add(Profile::WaitForCompositor, profileStart - painted);
        }
    }
    // Do not hold the owner handoff lock while replaying DDL or uploading GPU
    // tiles. WebCore can start recording its next update concurrently.
    auto& scene = *m_scene;
    for (const auto& layer : removed) layer->invalidateTarget();
    scene.layers = WTF::move(layers);
    OptionSet<CompositionReason> reasons { CompositionReason::RenderingUpdate, CompositionReason::VideoFrame, CompositionReason::Animation, CompositionReason::AsyncScrolling };
    flushScrollPositions(scene.layers, reasons);
    for (const auto& layer : scene.layers) layer->flushCompositingState(reasons);
    for (const auto& layer : scene.layers)
        if (layer->hasPendingBackingStoreTileUpdates()) layer->processPendingBackingStoreTileUpdates();
    Vector<Ref<SkiaCompositingLayer>> children;
    for (const auto& layer : roots) children.append(layer->ensureTarget());
    scene.root->setChildren(WTF::move(children));
    scene.root->setSize(FloatSize(cssViewport));
    TransformationMatrix transform;
    transform.scale(deviceScale);
    scene.root->setTransform(transform);
    IntSize size = deviceViewport;
    if (scene.size != size || scene.scale != deviceScale || scene.epoch != epoch) {
        scene.hasSubmitted = false;
        scene.unsubmittedDamage.reset();
        for (auto& frame : scene.framesInFlight) frame.obsolete = true;
        for (auto& slot : scene.slots) slot.damage.reset();
        std::lock_guard outputLock(m_output->mutex);
        for (auto& slot : m_output->slots) slot.ready = false;
        m_output->unacquiredDamage = { };
    }
    scene.size = size;
    scene.scale = deviceScale;
    scene.epoch = epoch;
    // Also wakes the owner, which may be holding back its next update.
    m_ownerRunLoop.dispatch([tree = m_scrollingTree] {
        if (tree) tree->didCompletePlatformRenderingUpdate();
    });
    if (m_profile) m_profile->add(Profile::Commit, MonotonicTime::now() - profileStart);
    return true;
}
bool ScarletLayerTree::completeFrames(ScarletSkiaVulkan& device)
{
    auto& frames = m_scene->framesInFlight;
    while (!frames.isEmpty()) {
        auto status = device.submissionStatus(*frames.first().submission);
        if (status == ScarletSkiaVulkan::SubmissionStatus::Pending) return true;
        auto frame = frames.takeFirst();
        if (status == ScarletSkiaVulkan::SubmissionStatus::Failed) {
            std::lock_guard lock(m_output->mutex);
            m_output->failed = true;
            return false;
        }
        auto time = MonotonicTime::now();
        if (m_profile) {
            m_profile->add(Profile::Gpu, time - frame.submittedAt);
            m_profile->report(time);
        }
        {
            std::lock_guard lock(m_output->mutex);
            auto& slot = m_output->slots[frame.slot];
            slot.reserved = false;
            // An obsolete frame shows a previous size, scale or navigation.
            if (!frame.obsolete) {
                // Only the latest unleased completion is retained.
                for (auto& other : m_output->slots) other.ready = false;
                slot.frame.generation = ++m_output->nextGeneration;
                slot.frame.epoch = frame.epoch;
                slot.frame.scale = frame.scale;
                slot.ready = true;
                m_output->unacquiredDamage.unite(frame.presentationDamage);
            }
            m_output->pending = !frames.isEmpty();
            ++m_output->counters.paints;
            m_output->counters.pixels += frame.paintedPixels;
        }
        {
            std::lock_guard lock(m_output->readyMutex);
            if (!frame.obsolete && m_output->ready) m_output->ready();
        }
        for (auto& callback : frame.callbacks) callback(time);
    }
    return true;
}
void ScarletLayerTree::render()
{
    RELEASE_ASSERT(!isMainThread());
    if (m_detached || !m_scene) return;
    if (m_scrollingTree) {
        m_scrollingTree->displayDidRefresh(m_scrollingTree->displayID());
        // WebKit needs display ticks even with no page damage: the owner may
        // be executing script while the scrolling thread advances its layers.
        if (m_scrollingTree->hasRecentActivity())
            m_timer.startOneShot(frameInterval);
    }
    auto device = PlatformDisplay::sharedDisplay().skiaVulkanContext();
    if (!device || !completeFrames(*device)) return;
    if (m_scene->framesInFlight.size() < maximumFramesInFlight)
        renderFrame(*device);
    // Nothing else reports a finished submission to this thread.
    if (!m_scene->framesInFlight.isEmpty() && (!m_timer.isActive() || m_timer.secondsUntilFire() > completionPollInterval))
        m_timer.startOneShot(completionPollInterval);
}
void ScarletLayerTree::renderFrame(ScarletSkiaVulkan& device)
{
    auto& scene = *m_scene;
    // Take the owner's scene at the frame boundary, together with the newest
    // scroll and animation state. This also paces the owner's next update.
    auto now = MonotonicTime::now();
    if (now < m_nextFrame) {
        if (m_compositionRequired || scene.animations)
            m_timer.startOneShot(m_nextFrame - now);
        return;
    }
    bool required = m_compositionRequired.exchange(false);
    required |= commit();
    if ((!required && !scene.animations) || scene.size.isEmpty()) return;
    OptionSet<CompositionReason> reasons { CompositionReason::VideoFrame, CompositionReason::Animation, CompositionReason::AsyncScrolling };
    flushScrollPositions(scene.layers, reasons);
    for (const auto& layer : scene.layers) layer->flushCompositingState(reasons);
    unsigned index = Output::slotCount;
    {
        std::lock_guard lock(m_output->mutex);
        for (unsigned i = 0; i < Output::slotCount; ++i) {
            auto& slot = m_output->slots[i];
            if (!slot.leased && !slot.ready && !slot.reserved) {
                index = i;
                slot.reserved = true;
                m_output->pending = true;
                break;
            }
        }
    }
    if (index == Output::slotCount) {
        // All images may be held by consumers. Inspect the scene without a
        // render target; never wait for a lease just to discover a no-op.
        auto delta = scene.unsubmittedDamage.value_or(Damage { scene.size });
        scene.animations = scene.root->collectDamage(scene.size, delta);
        if (!delta.isEmpty() || !scene.hasSubmitted) {
            for (auto& slot : scene.slots)
                if (slot.damage) slot.damage->add(delta);
            scene.unsubmittedDamage = WTF::move(delta);
            m_compositionRequired = true;
        } else {
            std::lock_guard lock(m_output->mutex);
            m_output->pending = !scene.framesInFlight.isEmpty();
        }
        return;
    }
    auto& target = scene.slots[index];
    if (!target.surface || target.size != scene.size) {
        target.surface = device.createSurface(scene.size.width(), scene.size.height());
        target.size = scene.size;
        target.damage.reset();
        if (!target.surface) {
            std::lock_guard lock(m_output->mutex);
            m_output->failed = true;
            return;
        }
        auto handle = target.surface->duplicateHandle();
        std::lock_guard lock(m_output->mutex);
        auto& frame = m_output->slots[index].frame;
        if (frame.handle >= 0) close(frame.handle);
        frame = { handle, static_cast<uint32_t>(scene.size.width()), static_cast<uint32_t>(scene.size.height()), 0, ++scene.imageIdentifier, scene.epoch, scene.scale };
    }
    auto prior = target.damage;
    auto paintStart = m_profile ? MonotonicTime::now() : MonotonicTime { };
    Scene::Frame frame;
    std::optional<Damage> delta { scene.unsubmittedDamage.value_or(Damage { scene.size }) };
    scene.animations = scene.root->paint(*target.surface->skSurface().getCanvas(), delta, prior, SK_ColorWHITE, &frame.callbacks, scene.hasSubmitted);
    for (auto& slot : scene.slots) {
        if (!delta) slot.damage.reset();
        else if (slot.damage) slot.damage->add(*delta);
    }
    if (scene.hasSubmitted && delta && delta->isEmpty()) {
        std::lock_guard lock(m_output->mutex);
        m_output->slots[index].reserved = false;
        m_output->pending = !scene.framesInFlight.isEmpty();
        if (scene.animations) m_timer.startOneShot(frameInterval);
        return;
    }
    Damage damage { scene.size, Damage::Mode::Full };
    if (prior && delta) { damage = *prior; damage.add(*delta); }
    for (auto rect : damage.rectsForPainting()) {
        rect.intersect(IntRect { IntPoint { }, scene.size });
        frame.paintedPixels += static_cast<uint64_t>(rect.width()) * rect.height();
    }
    frame.presentationDamage = { IntPoint { }, scene.size };
    if (scene.hasSubmitted && delta) {
        frame.presentationDamage = { };
        for (auto rect : delta->rectsForPainting()) {
            rect.intersect(IntRect { IntPoint { }, scene.size });
            frame.presentationDamage.unite(rect);
        }
    }
    frame.slot = index;
    frame.scale = scene.scale;
    frame.epoch = scene.epoch;
    // Keep the cadence of the previous boundary: timer latency must not
    // stretch every interval. A missed boundary starts a new cadence.
    m_nextFrame += frameInterval;
    if (m_nextFrame <= now) m_nextFrame = now + frameInterval;
    auto submitStart = m_profile ? MonotonicTime::now() : MonotonicTime { };
    frame.submission = device.submitAsync(*target.surface);
    if (!frame.submission) {
        std::lock_guard lock(m_output->mutex);
        m_output->failed = true;
        return;
    }
    if (m_profile) {
        frame.submittedAt = MonotonicTime::now();
        m_profile->add(Profile::Paint, submitStart - paintStart);
        m_profile->add(Profile::Submit, frame.submittedAt - submitStart);
    }
    // Later frames record what they change on top of this one.
    target.damage.emplace(scene.size);
    scene.unsubmittedDamage.reset();
    scene.hasSubmitted = true;
    scene.framesInFlight.append(WTF::move(frame));
}
int ScarletLayerTree::readback(uint64_t generation, Vector<uint8_t>& bytes, uint32_t& width, uint32_t& height)
{
    assertIsOwner();
    int result = 1;
    m_workQueue->dispatchSync([&] {
        unsigned index = Output::slotCount;
        {
            std::lock_guard lock(m_output->mutex);
            for (unsigned i = 0; i < Output::slotCount; ++i)
                if (m_output->slots[i].leased && m_output->slots[i].frame.generation == generation) index = i;
        }
        if (index == Output::slotCount || !m_scene) return;
        auto& slot = m_scene->slots[index];
        width = slot.size.width(); height = slot.size.height();
        auto info = SkImageInfo::Make(width, height, kBGRA_8888_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
        bytes.resize(info.computeMinByteSize());
        result = slot.surface->skSurface().readPixels(info, bytes.mutableSpan().data(), info.minRowBytes(), 0, 0) ? 0 : -1;
    });
    return result;
}
void ScarletLayerTree::detach()
{
    assertIsOwner();
    if (m_detached.exchange(true)) return;
    if (m_scrollInput) m_scrollInput->invalidate();
    waitUntilPaintingComplete();
    m_workQueue->dispatchSync([this] {
        m_timer.stop();
        m_scrollingTree = nullptr;
        if (m_scene) {
            m_scene->framesInFlight.clear();
            m_scene->root->setChildren({ });
            for (const auto& layer : m_scene->layers) layer->invalidateTarget();
            for (const auto& layer : m_removedLayers) layer->invalidateTarget();
            m_scene->root->invalidate();
            m_scene = nullptr;
        }
        std::lock_guard lock(m_output->mutex);
        m_output->live = false;
        m_output->wake = nullptr;
        m_output->pending = false;
        for (auto& slot : m_output->slots) slot.ready = false;
    });
    for (const auto& layer : layersSnapshot()) layer->invalidateClient();
    m_layers.clear();
    m_pendingLayers.clear();
    m_pendingRoots.clear();
    m_removedLayers.clear();
    m_rootLayer = nullptr;
    m_overlayLayer = nullptr;
    m_imageBackingStores.clear();
    m_paintingEngine = nullptr;
}
}
#endif
