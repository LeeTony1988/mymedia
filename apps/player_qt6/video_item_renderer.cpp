#include "video_item.h"
#include <mymedia/engine/video_converter.h>
#include <rhi/qrhi.h>
#include <rhi/qshader.h>
#include <QFile>
#include <QElapsedTimer>
#include <QThread>
#include <QMetaMethod>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>
#include <QQuickWindow>
#include "d3d11_frame_importer.h"
#include "video_frame_leases.h"
#if defined(Q_OS_WIN)
#include <rhi/qrhi_platform.h>
#include <wrl/client.h>
#include "d3d11_diagnostics.h"
using Microsoft::WRL::ComPtr;
#endif
#include "video_geometry.h"

using mymedia::engine::PixelFormat;
using mymedia::engine::GpuVideoFrame;
using mymedia::engine::NativePixelFormat;
using mymedia::engine::VideoFrame;
using VideoGeometry::VideoUniforms;

namespace
{
constexpr std::size_t kMaxTimingSamples{100000U};
constexpr quint64 kRenderedSignalStride{4U};
constexpr std::int64_t kNanosecondsPerMicrosecond{1000};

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
constexpr int kInterleavedBytes{2};
constexpr int kUniformBinding{0};
constexpr int kTextureBindingBase{1};
constexpr int kVertexCount{4};
constexpr int kCoordinates{2};
constexpr float kClearDepth{1.0F};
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

template<class Resource>
void releaseRhiResource(std::unique_ptr<Resource>& resource)
{
    if (!resource)
        return;
    // Defer native cleanup until the frame ends instead of stalling sync.
    resource->deleteLater();
    resource.release();
}
} // namespace

class VideoItemRenderer final : public QObject, public QQuickRhiItemRenderer
{
    Q_OBJECT
public:
    explicit VideoItemRenderer(VideoItem* item) : m_renderedFrames{item->m_renderedFrames}, m_leaseHolder{item->m_leaseHolder}
    {
        {
            RetiredLeases retired{};
            std::lock_guard lock{m_leaseHolder->m_mutex};
            retired.detachLocked(*m_leaseHolder);
            m_renderer = ++m_leaseHolder->m_rendererGeneration;
            m_generation = ++m_leaseHolder->m_leaseGeneration;
        }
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
        connect(this, &VideoItemRenderer::framePresented, item, [item](quint64 revision, quint64 epoch) {
            {
                std::lock_guard lock{item->m_mutex};
                if (revision != item->m_revision || item->m_acceptPausedSeekFrame)
                    return;
            }
            emit item->framePresented(epoch);
        }, Qt::QueuedConnection);
        const auto current{[holder = m_leaseHolder](quint64 renderer, quint64 generation) {
            std::lock_guard lock{holder->m_mutex};
            return holder->m_rendererGeneration == renderer && holder->m_leaseGeneration == generation;
        }};
        const auto currentRenderer{[holder = m_leaseHolder](quint64 renderer) {
            std::lock_guard lock{holder->m_mutex};
            return holder->m_rendererGeneration == renderer;
        }};
        connect(this, &VideoItemRenderer::sharedImportFailed, item,
            [item, current](quint64 renderer, quint64 generation, quint64 epoch) {
                if (current(renderer, generation))
                    emit item->sharedImportFailed(epoch);
            }, Qt::QueuedConnection);
        connect(this, &VideoItemRenderer::graphicsDeviceLost, item,
            [item, currentRenderer](quint64 renderer, qint32 reason) {
                if (currentRenderer(renderer))
                    emit item->graphicsDeviceLost(reason);
            }, Qt::QueuedConnection);
    }
    ~VideoItemRenderer() override
    {
        try
        {
            resetPipeline();
            releaseRhiResource(m_vertices);
            releaseRhiResource(m_uniforms);
            releaseRhiResource(m_sampler);
        }
        catch (...)
        {
            // The holder is independent of the QRhi cleanup path.
        }
    }

signals:
    void backendChanged(const QString& name);
    void renderStateChanged(quint64 revision, bool imported, quint64 rendered, bool released);
    void framePresented(quint64 revision, quint64 epoch);
    void graphicsDeviceLost(quint64 rendererGeneration, qint32 reason);
    void sharedImportFailed(quint64 rendererGeneration, quint64 leaseGeneration, quint64 epoch);

private:
    void initialize(QRhiCommandBuffer* cb) override;
    void synchronize(QQuickRhiItem* item) override;
    void render(QRhiCommandBuffer* cb) override;
    struct PlaneBindings
    {
        TextureInfo m_info{};
        std::array<std::unique_ptr<QRhiTexture>, kPlanarCount> m_textures{};
        std::unique_ptr<QRhiShaderResourceBindings> m_bindings{};
    };
    bool createBindings(PlaneBindings& view, PixelFormat format, const QSize& size);
    bool createPipeline(const QSize& size, PixelFormat format, TextureInfo info = {});
    bool prepareCpuFrame(QRhiResourceUpdateBatch* updates);
    bool prepareGpuFrame();
    void releaseBindings();
    void resetPipeline();
    void onFrameSwapped();
    void dropLeases();
    bool reportDeviceLoss();
    void updateUniforms(QRhiResourceUpdateBatch* updates, const QSize& viewport) const;

    QRhi* m_device{};
    D3D11FrameImporter m_importer{};
    QQuickWindow* m_window{};
    QMetaObject::Connection m_frameSwappedConnection{};
    quint64 m_revision{};
    VideoFrame m_frame{};
    std::shared_ptr<VideoItem::SnapshotSlot> m_slot{};
#if defined(Q_OS_WIN)
    ComPtr<ID3D11InfoQueue> m_debugQueue{};
#endif
    uint64_t m_renderer{};
    uint64_t m_generation{};
    bool m_skipped{};
    TextureInfo m_imported{};
    bool m_paused{};
    bool m_dirty{false};
    bool m_clearPending{false};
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
    std::vector<PlaneBindings> m_views{};
    std::size_t m_viewIndex{};
    std::array<QByteArray, kPlanarCount> m_packedPlanes{};
    std::unique_ptr<QRhiGraphicsPipeline> m_pipeline{};
    const std::shared_ptr<std::atomic<quint64>> m_renderedFrames;
    const std::shared_ptr<VideoItem::SharedLeaseHolder> m_leaseHolder;
};

void VideoItemRenderer::releaseBindings()
{
    for (PlaneBindings& view : m_views)
    {
        for (std::unique_ptr<QRhiTexture>& texture : view.m_textures)
            releaseRhiResource(texture);
        releaseRhiResource(view.m_bindings);
    }
    m_views.clear();
    m_viewIndex = 0U;
    releaseRhiResource(m_pipeline);
    m_packedPlanes = {};
    m_imported = {};
    m_dirty = true;
}

void VideoItemRenderer::resetPipeline()
{
    dropLeases();
    disconnect(m_frameSwappedConnection);
    m_frameSwappedConnection = {};
    m_window = nullptr;
    m_importer.reset();
    releaseBindings();
    m_frame = {};
    m_slot.reset();
    m_clearPending = false;
#if defined(Q_OS_WIN)
    mymedia::engine::d3d11::dumpDiagnostics(m_debugQueue.Get(), "qt-reset");
#endif
}

void VideoItemRenderer::onFrameSwapped()
{
#if defined(Q_OS_WIN)
    m_importer.swapped();
    mymedia::engine::d3d11::dumpDiagnostics(m_debugQueue.Get(), "qt-swap");
#endif
}

void VideoItemRenderer::dropLeases()
{
    RetiredLeases retired{};
    std::lock_guard lock{m_leaseHolder->m_mutex};
    if (m_renderer == m_leaseHolder->m_rendererGeneration && m_generation == m_leaseHolder->m_leaseGeneration)
        retired.detachLocked(*m_leaseHolder);
}

bool VideoItemRenderer::reportDeviceLoss()
{
    const qint32 reason{m_importer.removedReason(rhi())};
    if (!reason)
        return false;
#if defined(Q_OS_WIN)
    mymedia::engine::d3d11::dumpDiagnostics(m_debugQueue.Get(), "qt-device-lost");
#endif
    emit graphicsDeviceLost(m_renderer, reason);
    return true;
}

void VideoItemRenderer::initialize(QRhiCommandBuffer* cb)
{
    QRhiRenderTarget* target{renderTarget()};
    QRhiTexture* color{colorTexture() ? colorTexture() : resolveTexture()};
    const QRhiTexture::Format format{color ? color->format() : QRhiTexture::UnknownFormat};
    if (m_target != target || m_passId != target->renderPassDescriptor()->globalResourceId()
        || m_samples != target->sampleCount() || m_targetFormat != format)
    {
        releaseBindings();
        m_target = target;
        m_passId = target->renderPassDescriptor()->globalResourceId();
        m_samples = target->sampleCount();
        m_targetFormat = format;
    }
    if (m_device == rhi() && m_vertices)
        return;
    if (m_device && m_device != rhi())
    {
        // A new RHI may follow synchronization of the first software frame.
        {
            RetiredLeases retired{};
            std::lock_guard lock{m_leaseHolder->m_mutex};
            retired.detachLocked(*m_leaseHolder);
            m_renderer = ++m_leaseHolder->m_rendererGeneration;
            m_generation = ++m_leaseHolder->m_leaseGeneration;
        }
        releaseBindings();
    }
    m_device = rhi();
    m_importer.initialize(m_device);
    if (reportDeviceLoss())
        return;
#if defined(Q_OS_WIN)
    const QRhiD3D11NativeHandles* handles{m_device->backend() == QRhi::D3D11
        ? static_cast<const QRhiD3D11NativeHandles*>(m_device->nativeHandles()) : nullptr};
    m_debugQueue.Reset();
    if (handles && handles->dev && mymedia::engine::d3d11::isD3D11DebugEnabled())
    {
        ID3D11Device* device{static_cast<ID3D11Device*>(handles->dev)};
        device->QueryInterface(IID_PPV_ARGS(&m_debugQueue));
        std::fprintf(stderr, "[D3D11_DEBUG] qt=%p info_queue=%s\n", static_cast<void*>(device),
            m_debugQueue ? "available" : "unavailable");
    }
#endif
    emit backendChanged(QString::fromLatin1(m_device->backendName()));
    m_vertices.reset(m_device->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, sizeof(kVertices)));
    m_uniforms.reset(m_device->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(VideoUniforms)));
    m_sampler.reset(m_device->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
        QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_vertices->create() || !m_uniforms->create() || !m_sampler->create())
    {
        qWarning() << "Cannot create video buffers or sampler";
        releaseRhiResource(m_vertices);
        releaseRhiResource(m_uniforms);
        releaseRhiResource(m_sampler);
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
    QQuickWindow* window{source->window()};
    if (m_window && m_window != window)
        resetPipeline();
    if (!window)
        return;
    bool reset{};
    bool handled{};
    RetiredLeases retired{};
    {
        std::scoped_lock lock{source->m_mutex, m_leaseHolder->m_mutex};
        if (m_renderer != m_leaseHolder->m_rendererGeneration)
            return;
        if (m_generation != m_leaseHolder->m_leaseGeneration)
        {
            m_generation = m_leaseHolder->m_leaseGeneration;
            m_importer.presented();
        }
        if (m_revision == source->m_revision && m_window)
            return;
        m_revision = source->m_revision;
        m_importer.newPublication();
        m_paused = source->m_paused;
        m_skipped = false;
        if (!source->m_slot && !source->m_pendingFrame.valid())
        {
            if (!window->isExposed())
                reset = true;
            else
            {
                // Defer cleanup of imported QRhi views to render(), outside GUI synchronization.
                m_clearPending = true;
            }
            handled = true;
        }
        else
        {
            if (!m_window)
            {
                m_window = window;
                m_frameSwappedConnection = connect(window, &QQuickWindow::frameSwapped,
                    this, &VideoItemRenderer::onFrameSwapped, Qt::DirectConnection);
            }
            // A pause-only revision keeps the last submitted surface. The GUI
            // mailbox retains dimensions for bindings, but never a submitted lease.
            if (source->m_pendingFrame.valid() || m_slot != source->m_slot)
            {
                m_clearPending = false;
                retired.detachLocked(*m_leaseHolder);
                m_frame = source->m_pendingFrame;
                m_leaseHolder->m_pendingLease = std::move(m_frame.gpuFrame.frameLease);
                source->m_pendingFrame.gpuFrame = {};
            }
            m_slot = source->m_slot;
            static const QMetaMethod gpuSignal{QMetaMethod::fromSignal(&VideoItem::gpuStateChanged)};
            m_notifyLease = m_leaseHolder->m_pendingLease && source->isSignalConnected(gpuSignal);
            m_notifyGpuState = source->m_gpuZeroCopyActive != static_cast<bool>(m_slot);
        }
    }
    if (reset)
        resetPipeline();
    if (handled)
        return;
    m_dirty = true;
    VideoItem::recordTiming(VideoItem::TimingKind::Synchronize, timer);
}

bool VideoItemRenderer::createBindings(PlaneBindings& view, PixelFormat format, const QSize& size)
{
    const TextureInfo& info{m_imported};
    const bool p010{info.m_nativeFormat == NativePixelFormat::P010};
    const bool bgra{format == PixelFormat::Bgra32};
    const bool nv12{format == PixelFormat::Nv12};
    using Binding = QRhiShaderResourceBinding;
    QList<Binding> bindings{Binding::uniformBuffer(kUniformBinding, Binding::VertexStage | Binding::FragmentStage, m_uniforms.get())};
    const int planes{bgra ? kPackedCount : nv12 || p010 ? kSemiPlanarCount : kPlanarCount};
    for (int plane{0}; plane < planes; ++plane)
    {
        const QRhiTexture::Format planeFormat{bgra ? QRhiTexture::BGRA8
            : p010 ? (plane == 0 ? QRhiTexture::R16 : QRhiTexture::RG16)
            : nv12 && plane != 0 ? QRhiTexture::RG8 : QRhiTexture::R8};
        const QSize planeSize{plane == 0 ? size : VideoGeometry::chromaSize(size)};
        view.m_textures[plane].reset(m_device->newTexture(planeFormat, planeSize));
        if (!view.m_textures[plane])
            return false;
        const QRhiTexture::NativeTexture native{reinterpret_cast<quintptr>(info.m_nativeTexture), 0};
        if (!(info.m_nativeTexture ? view.m_textures[plane]->createFrom(native) : view.m_textures[plane]->create()))
        {
            qWarning() << "Cannot import plane" << plane << planeSize << info.m_surfaceId;
            return false;
        }
        bindings.append(Binding::sampledTexture(kTextureBindingBase + plane, Binding::FragmentStage,
            view.m_textures[plane].get(), m_sampler.get()));
    }
    view.m_bindings.reset(m_device->newShaderResourceBindings());
    view.m_bindings->setBindings(bindings.cbegin(), bindings.cend());
    if (!view.m_bindings->create())
    {
        qWarning() << "Cannot create video shader resource bindings";
        return false;
    }
    return true;
}

bool VideoItemRenderer::createPipeline(const QSize& size, PixelFormat format, TextureInfo info)
{
    releaseBindings();
    m_imported = info;
    const bool p010{info.m_nativeFormat == NativePixelFormat::P010};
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
        qWarning() << "Missing video shader";
        return false;
    }

    m_views.emplace_back();
    if (!createBindings(m_views.front(), format, size))
    {
        releaseBindings();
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
    m_pipeline->setShaderResourceBindings(m_views.front().m_bindings.get());
    m_pipeline->setRenderPassDescriptor(renderTarget()->renderPassDescriptor());
    if (m_pipeline->create())
        return true;
    qWarning() << "Cannot create video graphics pipeline";
    releaseBindings();
    return false;
}

bool VideoItemRenderer::prepareGpuFrame()
{
    TextureInfo info{};
    if (!m_importer.prepare(m_frame, m_slot, m_paused, info))
        return false;
    if (m_pipeline)
    {
        for (std::size_t index{}; index < m_views.size(); ++index)
        {
            if (m_views[index].m_info == info)
            {
                m_imported = info;
                m_viewIndex = index;
                return true;
            }
        }
    }
    if (!m_pipeline || !m_imported.m_nativeTexture || info.m_nativeFormat != m_imported.m_nativeFormat
        || info.m_codedSize != m_imported.m_codedSize || !info.m_surfaceId || !m_imported.m_surfaceId
        || m_views.size() >= mymedia::engine::kSharedOutputPoolSize)
    {
        if (!createPipeline(info.m_codedSize, PixelFormat::Nv12, info))
            return false;
    }
    else
    {
        m_imported = info;
        m_viewIndex = m_views.size();
        if (!createBindings(m_views.emplace_back(), PixelFormat::Nv12, info.m_codedSize))
        {
            releaseBindings();
            return false;
        }
    }
    PlaneBindings& view{m_views[m_viewIndex]};
    view.m_info = info;
    return true;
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
    if (!m_pipeline || m_imported.m_nativeTexture || m_views.front().m_textures.front()->pixelSize() != size
        || bgra != (m_views.front().m_textures.front()->format() == QRhiTexture::BGRA8)
        || (!bgra && nv12 != (m_views.front().m_textures.back() == nullptr)))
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
        if (!uploadPlane(updates, m_views.front().m_textures[plane].get(), m_frame, plane, m_packedPlanes[plane]))
        {
            qWarning() << "Invalid video plane" << plane;
            return false;
        }
    }
    m_dirty = false;
    return true;
}

void VideoItemRenderer::updateUniforms(QRhiResourceUpdateBatch* updates, const QSize& viewport) const
{
    VideoUniforms uniforms{};
    VideoGeometry::buildColorRows(m_frame.width, m_frame.height, uniforms,
        m_frame.colorSpace, m_frame.colorRange, m_imported.m_nativeFormat);
    uniforms.rect = VideoGeometry::letterboxNdc(viewport.width(), viewport.height(), m_frame.width, m_frame.height);
    if (m_imported.m_nativeTexture)
    {
        VideoGeometry::buildTextureBounds({m_frame.width, m_frame.height}, m_imported.m_codedSize, 0.0F, uniforms);
    }
    updates->updateDynamicBuffer(m_uniforms.get(), 0, sizeof(uniforms), &uniforms);
}

void VideoItemRenderer::render(QRhiCommandBuffer* cb)
{
    const QElapsedTimer renderTimer{startRenderTimer()};
    if (reportDeviceLoss())
    {
        VideoFrame pendingCpu{};
        if (!m_slot)
            pendingCpu = std::move(m_frame);
        resetPipeline();
        m_frame = std::move(pendingCpu);
        releaseRhiResource(m_vertices);
        releaseRhiResource(m_uniforms);
        releaseRhiResource(m_sampler);
        emit renderStateChanged(m_revision, false, 0U, true);
        return;
    }
    if (m_clearPending)
    {
        m_clearPending = false;
        m_importer.newPublication();
        releaseBindings();
        dropLeases();
        m_frame = {};
        m_slot.reset();
        m_importer.clearSource();
    }
    if (!m_vertices || m_device != rhi())
        initialize(cb);
    if (m_skipped)
        return;

    GpuVideoFrame& gpu{m_frame.gpuFrame};
    const bool importing{m_slot && gpu.sharedHandle && gpu.surfaceId};
    Lease renderLease{};
    {
        std::lock_guard lock{m_leaseHolder->m_mutex};
        if (m_renderer != m_leaseHolder->m_rendererGeneration || m_generation != m_leaseHolder->m_leaseGeneration)
            return;
        renderLease = m_leaseHolder->m_pendingLease ? m_leaseHolder->m_pendingLease : m_leaseHolder->m_activeLease;
    }
    if (importing && !renderLease)
        return;

    const QSize size{renderTarget()->pixelSize()};
    bool draw{m_pipeline && !m_dirty};
    bool importFailed{};
    if (m_dirty && m_vertices && m_slot)
    {
        draw = prepareGpuFrame();
        importFailed = importing && !draw;
    }
    const auto rejectFrame{[this, &gpu, &renderLease, importFailed](bool syncFailure) {
        const bool exhausted{syncFailure && m_importer.failed(gpu)};
        const bool lost{reportDeviceLoss()};
        if (lost || importFailed || (m_paused && m_slot) || exhausted)
            emit sharedImportFailed(m_renderer, m_generation, m_frame.epoch);
        renderLease.reset();
        dropLeases();
        m_frame = {};
        m_slot.reset();
        releaseBindings();
        m_importer.clearSource();
        m_skipped = true;
        emit renderStateChanged(m_revision, false, 0U, true);
    }};
    if (importFailed)
    {
        rejectFrame(false);
        return;
    }
    const bool shared{draw && importing};
    const bool capture{shared && m_paused};
    D3D11FrameImporter::ReadGuard mutexGuard{};
    if (shared)
    {
        using Result = D3D11FrameImporter::ReadResult;
        const Result result{m_importer.acquire(gpu, m_paused, mutexGuard)};
        if (result == Result::Failed || (result != Result::Ready && reportDeviceLoss()))
        {
            rejectFrame(true);
            return;
        }
        if (result == Result::Retry)
        {
            update();
            return;
        }
        if (result == Result::Skip || result == Result::Recover)
        {
            if (result == Result::Recover)
                emit sharedImportFailed(m_renderer, m_generation, m_frame.epoch);
            renderLease.reset();
            dropLeases();
            m_importer.clearSource();
            m_frame = {};
            m_slot.reset();
            m_dirty = false;
            m_skipped = true;
            emit renderStateChanged(m_revision, false, 0U, true);
            return;
        }
    }
    QRhiResourceUpdateBatch* updates{rhi()->nextResourceUpdateBatch()};
    if (m_dirty && m_vertices && !m_slot)
        draw = m_frame.valid() && prepareCpuFrame(updates);
    if (draw)
        updateUniforms(updates, size);
    QRhiCommandBuffer::BeginPassFlags flags{};
    if (shared)
        flags |= QRhiCommandBuffer::ExternalContent;
    cb->beginPass(renderTarget(), Qt::black, {kClearDepth, 0}, updates, flags);
    if (capture)
    {
        cb->beginExternal();
        const QElapsedTimer captureTimer{startRenderTimer()};
        m_importer.copySnapshot();
        VideoItem::recordTiming(VideoItem::TimingKind::SnapshotCapture, captureTimer);
        cb->endExternal();
    }
    if (draw)
    {
        m_dirty = false;
        cb->setGraphicsPipeline(m_pipeline.get());
        cb->setViewport(QRhiViewport{0, 0, float(size.width()), float(size.height())});
        cb->setShaderResources(m_views[m_viewIndex].m_bindings.get());
        const QRhiCommandBuffer::VertexInput input{m_vertices.get(), 0};
        cb->setVertexInput(0, 1, &input);
        cb->draw(kVertexCount);
    }
    if (shared)
    {
        // Execute Draw on the immediate context before returning the key.
        cb->beginExternal();
        const bool released{mutexGuard.release()};
        cb->endExternal();
        if (!released)
        {
            cb->endPass();
            rejectFrame(true);
            return;
        }
    }
    cb->endPass();
    if (draw)
        m_importer.presented();
    if (draw && shared && !capture)
    {
        std::lock_guard lock{m_leaseHolder->m_mutex};
        if (m_generation == m_leaseHolder->m_leaseGeneration && m_leaseHolder->m_pendingLease == renderLease)
            m_leaseHolder->m_activeLease = std::move(m_leaseHolder->m_pendingLease);
    }
    if (draw && capture)
    {
        gpu = {};
        renderLease.reset();
        dropLeases();
        m_importer.publishSnapshot(m_slot, m_frame, m_imported);
    }
    const quint64 rendered{draw ? m_renderedFrames->fetch_add(1U, std::memory_order_relaxed) + 1U : 0U};
    if (m_notifyLease || m_notifyGpuState || (!draw && m_slot) || (draw && rendered % kRenderedSignalStride == 0U))
        emit renderStateChanged(m_revision, draw && m_imported.m_nativeTexture, rendered, m_notifyLease);
    if (draw && m_paused && (!m_slot || capture))
        emit framePresented(m_revision, m_frame.epoch);
    m_notifyLease = false;
    m_notifyGpuState = false;
    VideoItem::recordTiming(VideoItem::TimingKind::Render, renderTimer);
}

QQuickRhiItemRenderer* VideoItem::createRenderer()
{
    return std::make_unique<VideoItemRenderer>(this).release();
}

void VideoItem::recordImport(uint64_t RenderTelemetry::*counter)
{
    if (!RenderTimingStore::m_enabled.load(std::memory_order_relaxed))
        return;
    RenderTimingStore& store{renderTimingStore()};
    std::lock_guard lock{store.m_mutex};
    ++(store.m_telemetry.*counter);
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

#include "video_item_renderer.moc"
