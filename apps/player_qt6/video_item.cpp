#include "video_item.h"
#include <mymedia/engine/video_converter.h>
#include <rhi/qrhi.h>
#include <rhi/qshader.h>
#include <QFile>
#include <QElapsedTimer>
#include <QThread>
#include <QMetaMethod>
#include <array>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>
#include "shared_frame_consumer.h"
#include "video_geometry.h"

using mymedia::engine::ColorRange;
using mymedia::engine::ColorSpace;
using mymedia::engine::PixelFormat;
using mymedia::engine::GpuVideoFrame;
using mymedia::engine::SharedPixelFormat;
using mymedia::engine::VideoFrame;
using VideoGeometry::VideoUniforms;

namespace
{
inline constexpr std::size_t kMaxTimingSamples{100000U};
inline constexpr quint64 kRenderedSignalStride{4U};
inline constexpr std::int64_t kNanosecondsPerMicrosecond{1000};

struct RenderTimingStore
{
    inline static std::atomic<bool> m_enabled{false};
    std::mutex m_mutex{};
    VideoItem::RenderTelemetry m_telemetry{};
};

RenderTimingStore& renderTimingStore()
{
    static RenderTimingStore store{};
    return store;
}

QElapsedTimer startRenderTimer()
{
    QElapsedTimer timer{};
    if (RenderTimingStore::m_enabled.load(std::memory_order_acquire))
        timer.start();
    return timer;
}

void appendTiming(std::vector<std::int64_t>& samples, std::int64_t elapsedUs)
{
    if (samples.size() < kMaxTimingSamples)
        samples.push_back(elapsedUs);
}

constexpr int kPackedCount{1};
constexpr int kBgraBytes{4};
constexpr int kPlanarCount{3};
constexpr int kSemiPlanarCount{2};
constexpr int kChromaSubsample{2};
constexpr int kInterleavedBytes{2};
constexpr int kUniformBinding{0};
constexpr int kTextureBindingBase{1};
constexpr int kVertexCount{4};
constexpr int kCoordinates{2};
constexpr int kVertexStride{kCoordinates * sizeof(float)};
constexpr float kVertices[kVertexCount][kCoordinates]{{0, 0}, {1, 0}, {0, 1}, {1, 1}};

QShader readShader(const QString& path)
{
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly))
    {
        qWarning() << "Unable to open shader" << path;
        return {};
    }
    return QShader::fromSerialized(file.readAll());
}

QSize chromaSize(const QSize& size)
{
    return {qCeil(double(size.width()) / kChromaSubsample), qCeil(double(size.height()) / kChromaSubsample)};
}

bool uploadPlane(QRhiResourceUpdateBatch* updates, QRhiTexture* texture, const VideoFrame& frame, int plane,
    QByteArray& packed)
{
    const QSize size{texture->pixelSize()};
    const qint64 stride{frame.linesize[plane]};
    const int bytesPerPixel{texture->format() == QRhiTexture::BGRA8 ? kBgraBytes
        : texture->format() == QRhiTexture::RG8 ? kInterleavedBytes : 1};
    const qint64 rowBytes{qint64(size.width()) * bytesPerPixel};
    const uint8_t* source{frame.data[plane]};
    if (!source || std::abs(stride) < rowBytes)
        return false;

    QRhiTextureSubresourceUploadDescription sub{};
    sub.setSourceSize(size);
    const qsizetype packedSize{static_cast<qsizetype>(rowBytes * size.height())};
    if (packed.size() != packedSize)
        packed.resize(packedSize);
    if (stride == rowBytes)
    {
        std::memcpy(packed.data(), source, static_cast<std::size_t>(packedSize));
    }
    else
    {
        for (int row{0}; row < size.height(); ++row)
            std::memcpy(packed.data() + row * rowBytes, source + row * stride, static_cast<std::size_t>(rowBytes));
    }
    sub.setData(packed);
    updates->uploadTexture(texture, QRhiTextureUploadDescription{QRhiTextureUploadEntry{0, 0, sub}});
    return true;
}
} // namespace

// A delegate can disappear between synchronize and render. Keep only the
// completed private texture here, never the producer lease or a QRhi object.
struct VideoItem::SnapshotSlot
{
    mutable std::mutex m_mutex{};
    std::shared_ptr<PrivateVideoTexture> m_texture{};
    ColorSpace m_colorSpace{};
    ColorRange m_colorRange{};
};

class VideoItemRenderer final : public QObject, public QQuickRhiItemRenderer
{
    Q_OBJECT
public:
    explicit VideoItemRenderer(VideoItem* item) : m_renderedFrames{item->m_renderedFrames}
    {
        const auto updateBackend{[item](const QString& name) {
            if (item->m_backend == name)
                return;
            item->m_backend = name;
            emit item->rhiBackendNameChanged();
        }};
        const auto notifyFrame{[item](quint64 revision, bool imported, quint64 rendered, bool released) {
            bool changed{};
            {
                std::lock_guard lock{item->m_mutex};
                if (item->m_revision == revision)
                    changed = std::exchange(item->m_gpuZeroCopyActive, imported) != imported;
            }
            if (changed || released)
                emit item->gpuStateChanged();
            if (rendered && rendered % kRenderedSignalStride == 0U)
                emit item->renderedFramesChanged();
        }};
        connect(this, &VideoItemRenderer::backendChanged, item, updateBackend, Qt::QueuedConnection);
        connect(this, &VideoItemRenderer::renderStateChanged, item, notifyFrame, Qt::QueuedConnection);
    }
signals:
    void backendChanged(const QString& name);
    void renderStateChanged(quint64 revision, bool imported, quint64 rendered, bool released);

private:
    void initialize(QRhiCommandBuffer* cb) override;
    void synchronize(QQuickRhiItem* item) override;
    void render(QRhiCommandBuffer* cb) override;
    bool createPipeline(const QSize& size, PixelFormat format, std::shared_ptr<PrivateVideoTexture> texture = {});
    bool prepareCpuFrame(QRhiResourceUpdateBatch* updates);
    int32_t prepareGpuFrame();
    void resetPipeline();

    QRhi* m_device{};
    quint64 m_revision{};
    VideoFrame m_frame{};
    std::shared_ptr<VideoItem::SnapshotSlot> m_slot{};
    SharedFrameConsumer m_consumer{};
    std::shared_ptr<PrivateVideoTexture> m_imported{};
    bool m_dirty{false};
    mymedia::engine::VideoConverter m_converter{};
    QRhiRenderTarget* m_target{};
    quint64 m_passId{};
    int m_samples{};
    QRhiTexture::Format m_targetFormat{QRhiTexture::UnknownFormat};
    bool m_notifyGpuState{};
    bool m_notifyLease{};
    std::unique_ptr<QRhiBuffer> m_vertices{};
    std::unique_ptr<QRhiBuffer> m_uniforms{};
    std::unique_ptr<QRhiSampler> m_sampler{};
    std::array<std::unique_ptr<QRhiTexture>, kPlanarCount> m_textures{};
    std::array<QByteArray, kPlanarCount> m_packedPlanes{};
    std::unique_ptr<QRhiShaderResourceBindings> m_bindings{};
    std::unique_ptr<QRhiGraphicsPipeline> m_pipeline{};
    const std::shared_ptr<std::atomic<quint64>> m_renderedFrames;
};

void VideoItemRenderer::resetPipeline()
{
    m_pipeline.reset();
    m_bindings.reset();
    m_textures = {};
    m_packedPlanes = {};
    m_imported.reset();
    m_consumer.reset();
    m_dirty = true;
}

void VideoItemRenderer::initialize(QRhiCommandBuffer* cb)
{
    QRhiRenderTarget* target{renderTarget()};
    QRhiTexture* color{colorTexture() ? colorTexture() : resolveTexture()};
    const QRhiTexture::Format format{color ? color->format() : QRhiTexture::UnknownFormat};
    if (m_target != target || m_passId != target->renderPassDescriptor()->globalResourceId()
        || m_samples != target->sampleCount() || m_targetFormat != format)
    {
        resetPipeline();
        m_target = target;
        m_passId = target->renderPassDescriptor()->globalResourceId();
        m_samples = target->sampleCount();
        m_targetFormat = format;
    }
    if (m_device == rhi() && m_vertices)
        return;
    resetPipeline();
    m_device = rhi();
    emit backendChanged(QString::fromLatin1(m_device->backendName()));
    m_vertices.reset(m_device->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, sizeof(kVertices)));
    m_uniforms.reset(m_device->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(VideoUniforms)));
    m_sampler.reset(m_device->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None, QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_vertices->create() || !m_uniforms->create() || !m_sampler->create())
    {
        qWarning() << "Cannot create video buffers or sampler";
        m_vertices.reset();
        return;
    }
    QRhiResourceUpdateBatch* updates{m_device->nextResourceUpdateBatch()};
    updates->uploadStaticBuffer(m_vertices.get(), kVertices);
    cb->resourceUpdate(updates);
}

void VideoItemRenderer::synchronize(QQuickRhiItem* item)
{
    const QElapsedTimer timer{startRenderTimer()};
    VideoItem* source{static_cast<VideoItem*>(item)};
    {
        std::lock_guard lock{source->m_mutex};
        if (m_revision == source->m_revision)
            return;
        m_revision = source->m_revision;
        m_frame = source->m_pendingFrame;
        source->m_pendingFrame.gpuFrame = {};
        m_slot = source->m_slot;
        // The steady-state path needs no per-publication GUI event unless a
        // property observer actually tracks the transient mailbox lease.
        static const QMetaMethod gpuSignal{QMetaMethod::fromSignal(&VideoItem::gpuStateChanged)};
        m_notifyLease = m_frame.gpuFrame.slotLease && source->isSignalConnected(gpuSignal);
        m_notifyGpuState = source->m_gpuZeroCopyActive != static_cast<bool>(m_slot);
        if (!m_slot && !m_frame.valid())
            resetPipeline();
    }
    m_dirty = true;
    VideoItem::recordTiming(VideoItem::TimingKind::Synchronize, timer);
}

bool VideoItemRenderer::createPipeline(const QSize& size, PixelFormat format, std::shared_ptr<PrivateVideoTexture> texture)
{
    resetPipeline();
    m_imported = std::move(texture);
    const bool p010{m_imported && m_imported->format() == SharedPixelFormat::P010};
    const bool bgra{format == PixelFormat::Bgra32};
    const bool nv12{format == PixelFormat::Nv12};
    static const QShader vertex{readShader(QStringLiteral(":/shaders/video.vert.qsb"))};
    static const QShader bgraFragment{readShader(QStringLiteral(":/shaders/bgra.frag.qsb"))};
    static const QShader p010Fragment{readShader(QStringLiteral(":/shaders/p010.frag.qsb"))};
    static const QShader nv12Fragment{readShader(QStringLiteral(":/shaders/nv12.frag.qsb"))};
    static const QShader planarFragment{readShader(QStringLiteral(":/shaders/yuv420p.frag.qsb"))};
    const QShader& fragment{bgra ? bgraFragment : p010 ? p010Fragment : nv12 ? nv12Fragment : planarFragment};
    if (!vertex.isValid() || !fragment.isValid())
    {
        resetPipeline();
        return false;
    }

    using Binding = QRhiShaderResourceBinding;
    QList<Binding> bindings{Binding::uniformBuffer(kUniformBinding, Binding::VertexStage | Binding::FragmentStage, m_uniforms.get())};
    const int planes{bgra ? kPackedCount : nv12 || p010 ? kSemiPlanarCount : kPlanarCount};
    for (int plane{0}; plane < planes; ++plane)
    {
        const QRhiTexture::Format planeFormat{bgra ? QRhiTexture::BGRA8
            : p010 ? (plane == 0 ? QRhiTexture::R16 : QRhiTexture::RG16)
            : nv12 && plane != 0 ? QRhiTexture::RG8 : QRhiTexture::R8};
        m_textures[plane].reset(m_device->newTexture(planeFormat, plane == 0 ? size : chromaSize(size)));
        if (!(m_imported ? m_imported->importPlane(m_textures[plane].get()) : m_textures[plane]->create()))
        {
            resetPipeline();
            return false;
        }
        bindings.append(Binding::sampledTexture(kTextureBindingBase + plane, Binding::FragmentStage, m_textures[plane].get(), m_sampler.get()));
    }
    m_bindings.reset(m_device->newShaderResourceBindings());
    m_bindings->setBindings(bindings.cbegin(), bindings.cend());
    if (!m_bindings->create())
    {
        resetPipeline();
        return false;
    }
    QRhiVertexInputLayout layout{};
    layout.setBindings({{kVertexStride}});
    layout.setAttributes({{0, 0, QRhiVertexInputAttribute::Float2, 0}});
    m_pipeline.reset(m_device->newGraphicsPipeline());
    m_pipeline->setTopology(QRhiGraphicsPipeline::TriangleStrip);
    m_pipeline->setSampleCount(renderTarget()->sampleCount());
    m_pipeline->setShaderStages({{QRhiShaderStage::Vertex, vertex}, {QRhiShaderStage::Fragment, fragment}});
    m_pipeline->setVertexInputLayout(layout);
    m_pipeline->setShaderResourceBindings(m_bindings.get());
    m_pipeline->setRenderPassDescriptor(renderTarget()->renderPassDescriptor());
    if (m_pipeline->create())
        return true;
    resetPipeline();
    return false;
}

int32_t VideoItemRenderer::prepareGpuFrame()
{
    const GpuVideoFrame& gpu{m_frame.gpuFrame};
    if (!m_vertices || !m_slot)
        return SharedFrameConsumer::kFailure;
    std::shared_ptr<PrivateVideoTexture> texture{};
    {
        std::lock_guard lock{m_slot->m_mutex};
        texture = m_slot->m_texture;
        if (!gpu.slotLease)
        {
            m_frame.colorSpace = m_slot->m_colorSpace;
            m_frame.colorRange = m_slot->m_colorRange;
        }
    }
    if (gpu.slotLease && (!texture || !texture->compatible(m_device)
        || texture->size() != QSize{gpu.width, gpu.height} || texture->format() != gpu.sharedFormat))
    {
        texture = std::make_shared<PrivateVideoTexture>();
        const int32_t result{texture->create(m_device, gpu)};
        if (result != SharedFrameConsumer::kSuccess)
            return result;
    }
    if (!texture || !texture->compatible(m_device))
        return SharedFrameConsumer::kFailure;
    const QSize size{texture->size()};
    m_frame.width = size.width();
    m_frame.height = size.height();
    if ((!m_pipeline || m_imported != texture)
        && !createPipeline(size, texture->format() == SharedPixelFormat::Bgra8 ? PixelFormat::Bgra32 : PixelFormat::Nv12, texture))
        return SharedFrameConsumer::kFailure;
    return gpu.slotLease ? m_consumer.open(m_device, gpu) : SharedFrameConsumer::kSuccess;
}

bool VideoItemRenderer::prepareCpuFrame(QRhiResourceUpdateBatch* updates)
{
    const QSize size{m_frame.width, m_frame.height};
    if (m_frame.format != PixelFormat::Yuv420p && m_frame.format != PixelFormat::Nv12
        && m_frame.format != PixelFormat::Bgra32)
    {
        VideoFrame converted{};
        const mymedia::base::Status status{m_converter.convert(m_frame, PixelFormat::Yuv420p, converted)};
        if (!status.ok())
        {
            qWarning() << "Video conversion failed:" << QString::fromStdString(status.message);
            return false;
        }
        m_frame = std::move(converted);
    }
    const bool nv12{m_frame.format == PixelFormat::Nv12};
    const bool bgra{m_frame.format == PixelFormat::Bgra32};
    if (!m_pipeline || m_imported || m_textures.front()->pixelSize() != size
        || bgra != (m_textures.front()->format() == QRhiTexture::BGRA8)
        || (!bgra && nv12 != (m_textures.back() == nullptr)))
    {
        if (!createPipeline(size, m_frame.format))
        {
            qWarning() << "Could not initialize video pipeline for" << size;
            return false;
        }
    }
    const int planes{bgra ? kPackedCount : nv12 ? kSemiPlanarCount : kPlanarCount};
    for (int plane{0}; plane < planes; ++plane)
    {
        if (!uploadPlane(updates, m_textures[plane].get(), m_frame, plane, m_packedPlanes[plane]))
        {
            qWarning() << "Invalid video plane" << plane;
            return false;
        }
    }
    m_dirty = false;
    return true;
}

void VideoItemRenderer::render(QRhiCommandBuffer* cb)
{
    const QElapsedTimer renderTimer{startRenderTimer()};
    const QSize size{renderTarget()->pixelSize()};
    QRhiResourceUpdateBatch* updates{rhi()->nextResourceUpdateBatch()};
    m_consumer.discardInactive();
    GpuVideoFrame& gpu{m_frame.gpuFrame};
    const bool consume{gpu.valid()};
    if (!consume && gpu.slotLease)
        gpu = {}; // An invalidated publication was never acquired.
    bool draw{m_pipeline && !m_dirty};
    int32_t result{SharedFrameConsumer::kSuccess};
    if (m_dirty && m_slot)
    {
        result = prepareGpuFrame();
        draw = result == SharedFrameConsumer::kSuccess;
    }
    else if (consume)
    {
        // A shared publication without its snapshot slot must still report a
        // failure so the producer can degrade to the next output path.
        result = SharedFrameConsumer::kFailure;
        draw = false;
    }
    else if (m_dirty && m_vertices && m_frame.valid())
        draw = prepareCpuFrame(updates);
    if (draw)
    {
        VideoUniforms uniforms{};
        const bool p010{m_imported && m_imported->format() == SharedPixelFormat::P010};
        VideoGeometry::buildColorRows(m_frame.width, m_frame.height, uniforms,
            p010 ? ColorSpace::Bt709 : m_frame.colorSpace, p010 ? ColorRange::Limited : m_frame.colorRange);
        uniforms.rect = VideoGeometry::letterboxNdc(size.width(), size.height(), m_frame.width, m_frame.height);
        updates->updateDynamicBuffer(m_uniforms.get(), 0, sizeof(uniforms), &uniforms);
    }
    QRhiCommandBuffer::BeginPassFlags flags{};
    if (consume && draw)
        flags |= QRhiCommandBuffer::ExternalContent;
    cb->beginPass(renderTarget(), Qt::black, {1.0F, 0}, updates, flags);
    if (consume)
    {
        if (draw)
        {
            const QElapsedTimer captureTimer{startRenderTimer()};
            // beginExternal flushes the queued pass setup; endExternal restores
            // the render target and RHI cache before the draw is recorded.
            cb->beginExternal();
            result = m_consumer.copy(gpu.slotIndex, *m_imported);
            cb->endExternal();
            VideoItem::recordTiming(VideoItem::TimingKind::SnapshotCapture, captureTimer);
        }
        draw = result == SharedFrameConsumer::kSuccess;
        if (draw && m_slot)
        {
            std::lock_guard lock{m_slot->m_mutex};
            m_slot->m_texture = m_imported;
            m_slot->m_colorSpace = m_frame.colorSpace;
            m_slot->m_colorRange = m_frame.colorRange;
        }
        else
            m_consumer.reset();
        gpu.slotLease->finishConsumption(result);
        gpu = {};
    }
    if (draw)
    {
        m_dirty = false;
        cb->setGraphicsPipeline(m_pipeline.get());
        cb->setViewport(QRhiViewport{0, 0, float(size.width()), float(size.height())});
        cb->setShaderResources(m_bindings.get());
        const QRhiCommandBuffer::VertexInput input{m_vertices.get(), 0};
        cb->setVertexInput(0, 1, &input);
        cb->draw(kVertexCount);
    }
    cb->endPass();
    const quint64 rendered{draw ? m_renderedFrames->fetch_add(1U, std::memory_order_relaxed) + 1U : 0U};
    if (m_notifyLease || (draw && (m_notifyGpuState || rendered % kRenderedSignalStride == 0U)))
        emit renderStateChanged(m_revision, draw && m_imported != nullptr, rendered, m_notifyLease);
    m_notifyLease = false;
    m_notifyGpuState = false;
    VideoItem::recordTiming(VideoItem::TimingKind::Render, renderTimer);
}

VideoItem::VideoItem(QQuickItem* parent) : QQuickRhiItem{parent}
{
}

VideoItem::~VideoItem()
{
    // Stop the borrowed sink before the mailbox or QObject base is destroyed.
    emit aboutToDetach();
}

QQuickRhiItemRenderer* VideoItem::createRenderer()
{
    return std::make_unique<VideoItemRenderer>(this).release();
}

void VideoItem::onVideoFrame(VideoFrame frame)
{
    if (!frame.valid())
        return;
    bool notifyGpuState{};
    {
        std::lock_guard lock{m_mutex};
        // An empty paused delegate may receive one seek landing frame.
        if (!m_paneActive || (m_paused && (m_slot || m_pendingFrame.valid())))
            return;
        if (frame.gpuFrame.valid())
        {
            if (!m_slot)
                m_slot = std::make_shared<SnapshotSlot>();
            notifyGpuState = !m_pendingFrame.gpuFrame.slotLease;
        }
        else
        {
            m_slot.reset();
            notifyGpuState = std::exchange(m_gpuZeroCopyActive, false)
                || m_pendingFrame.gpuFrame.slotLease != nullptr;
        }
        std::swap(frame, m_pendingFrame);
        ++m_revision;
    }
    if (notifyGpuState)
    {
        if (QThread::currentThread() == thread())
            emit gpuStateChanged();
        else
            QMetaObject::invokeMethod(this, &VideoItem::gpuStateChanged, Qt::QueuedConnection);
    }
    if (QThread::currentThread() == thread())
    {
        m_updateScheduled.store(false, std::memory_order_release);
        publishFrame();
    }
    else if (!m_updateScheduled.exchange(true))
        QMetaObject::invokeMethod(this, &VideoItem::publishFrame, Qt::QueuedConnection);
}

void VideoItem::submitGpuFrame(const GpuVideoFrame& frame)
{
    if (!frame.valid())
        return;
    VideoFrame next{};
    next.width = frame.width;
    next.height = frame.height;
    next.format = frame.format;
    next.ptsSec = frame.ptsSec;
    next.durationSec = frame.durationSec;
    next.epoch = frame.epoch;
    next.gpuFrame = frame;
    onVideoFrame(std::move(next));
}

void VideoItem::setPaneActive(bool active)
{
    {
        std::lock_guard lock{m_mutex};
        m_paneActive = active;
        if (active)
            return;
    }
    clear();
}

void VideoItem::setPausedSnapshot(bool paused)
{
    bool dropped{};
    {
        std::lock_guard lock{m_mutex};
        if (m_paused == paused)
            return;
        m_paused = paused;
        if (paused && m_pendingFrame.gpuFrame.slotLease)
        {
            const PausedFrame cached{completedSnapshot(m_slot)};
            if (cached.slot)
            {
                // Only a completed private copy can supersede the pending publication.
                m_pendingFrame = cached.frame;
                dropped = true;
            }
        }
        ++m_revision;
    }
    if (dropped)
        emit gpuStateChanged();
    publishFrame();
}

VideoItem::PausedFrame VideoItem::completedSnapshot(const std::shared_ptr<SnapshotSlot>& slot)
{
    if (!slot)
        return {};
    std::lock_guard lock{slot->m_mutex};
    if (!slot->m_texture)
        return {};
    VideoFrame frame{};
    frame.width = slot->m_texture->size().width();
    frame.height = slot->m_texture->size().height();
    frame.colorSpace = slot->m_colorSpace;
    frame.colorRange = slot->m_colorRange;
    return {frame, slot};
}

VideoItem::PausedFrame VideoItem::pausedFrame() const
{
    std::lock_guard lock{m_mutex};
    if (!m_paused)
        return {};
    if (m_slot)
        return completedSnapshot(m_slot);
    if (!m_pendingFrame.valid() || m_pendingFrame.gpuFrame.slotLease)
        return {};
    return {m_pendingFrame, {}};
}

void VideoItem::restorePausedFrame(const PausedFrame& saved)
{
    const PausedFrame ready{saved.slot ? completedSnapshot(saved.slot) : saved};
    if (!ready.slot && (!ready.frame.valid() || ready.frame.gpuFrame.slotLease))
        return;
    {
        std::lock_guard lock{m_mutex};
        if (!m_paused || !m_paneActive || m_pendingFrame.gpuFrame.slotLease)
            return;
        m_pendingFrame = ready.frame;
        m_slot = ready.slot;
        ++m_revision;
    }
    publishFrame();
}

VideoItem::PendingCapture VideoItem::takePendingCapture()
{
    PendingCapture capture{};
    {
        std::lock_guard lock{m_mutex};
        if (!m_paused || !m_slot)
            return {};
        // If synchronize already ran, only the slot follows the in-flight render.
        capture = {std::exchange(m_pendingFrame, {}), std::exchange(m_slot, {})};
        ++m_revision;
    }
    if (capture.publication.gpuFrame.slotLease)
        emit gpuStateChanged();
    publishFrame();
    return capture;
}

void VideoItem::resumeCapture(PendingCapture& capture)
{
    if (!capture.publication.gpuFrame.valid())
        return;
    {
        std::lock_guard lock{m_mutex};
        if (!m_paused || !m_paneActive)
            return;
        m_pendingFrame = std::move(capture.publication);
        m_slot = std::move(capture.slot);
        capture = {};
        ++m_revision;
    }
    emit gpuStateChanged();
    publishFrame();
}

void VideoItem::publishFrame()
{
    m_updateScheduled.store(false);
    QSize size{};
    {
        std::lock_guard lock{m_mutex};
        size = {m_pendingFrame.width, m_pendingFrame.height};
    }
    if (size != m_frameSize)
    {
        const bool hadFrame{hasFrame()};
        m_frameSize = size;
        emit frameSizeChanged();
        if (hadFrame != hasFrame())
            emit hasFrameChanged();
    }
    update();
}

void VideoItem::clear()
{
    VideoFrame previous{};
    bool gpuStateWasActive{};
    {
        std::lock_guard lock{m_mutex};
        std::swap(previous, m_pendingFrame);
        m_slot.reset();
        gpuStateWasActive = std::exchange(m_gpuZeroCopyActive, false) || previous.gpuFrame.slotLease != nullptr;
        ++m_revision;
    }
    if (gpuStateWasActive)
        emit gpuStateChanged();
    publishFrame();
}

QString VideoItem::rhiBackendName() const
{
    return m_backend;
}
bool VideoItem::hasFrame() const
{
    return !m_frameSize.isEmpty();
}
int VideoItem::frameWidth() const
{
    return m_frameSize.width();
}
int VideoItem::frameHeight() const
{
    return m_frameSize.height();
}
quint64 VideoItem::renderedFrames() const
{
    return m_renderedFrames->load(std::memory_order_relaxed);
}

bool VideoItem::gpuZeroCopyActive() const
{
    std::lock_guard lock{m_mutex};
    return m_gpuZeroCopyActive;
}

bool VideoItem::hasGpuLease() const
{
    std::lock_guard lock{m_mutex};
    return m_pendingFrame.gpuFrame.slotLease != nullptr;
}

void VideoItem::resetRenderTelemetry(bool enable)
{
    RenderTimingStore& store{renderTimingStore()};
    std::lock_guard lock{store.m_mutex};
    store.m_telemetry = {};
    RenderTimingStore::m_enabled.store(enable, std::memory_order_release);
}

VideoItem::RenderTelemetry VideoItem::renderTelemetry()
{
    RenderTimingStore& store{renderTimingStore()};
    std::lock_guard lock{store.m_mutex};
    return store.m_telemetry;
}

void VideoItem::recordTiming(TimingKind kind, const QElapsedTimer& timer)
{
    if (!timer.isValid())
        return;
    const std::int64_t elapsedUs{timer.nsecsElapsed() / kNanosecondsPerMicrosecond};
    RenderTimingStore& store{renderTimingStore()};
    std::lock_guard lock{store.m_mutex};
    if (!RenderTimingStore::m_enabled.load(std::memory_order_relaxed))
        return;
    switch (kind)
    {
    case TimingKind::Synchronize:
        appendTiming(store.m_telemetry.synchronizeUs, elapsedUs);
        break;
    case TimingKind::SnapshotCapture:
        appendTiming(store.m_telemetry.snapshotCaptureUs, elapsedUs);
        break;
    case TimingKind::Render:
        appendTiming(store.m_telemetry.renderUs, elapsedUs);
        break;
    }
}

#include "video_item.moc"
