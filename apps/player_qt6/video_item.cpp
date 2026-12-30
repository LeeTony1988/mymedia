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
#include <QQuickWindow>
#if defined(Q_OS_WIN)
#include <rhi/qrhi_platform.h>
#include "d3d11_adapter.h"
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
constexpr int kSingleSlice{1};
constexpr int kBgraBytes{4};
constexpr int kPlanarCount{3};
constexpr int kSemiPlanarCount{2};
constexpr std::size_t kMaxRetiredLeases{4U};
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

struct TextureInfo
{
    void* m_nativeTexture{};
    QSize m_codedSize{};
    uint32_t m_arraySize{};
    NativePixelFormat m_nativeFormat{NativePixelFormat::Nv12};

    bool operator==(const TextureInfo& other) const
    {
        return m_nativeTexture == other.m_nativeTexture && m_codedSize == other.m_codedSize
            && m_arraySize == other.m_arraySize && m_nativeFormat == other.m_nativeFormat;
    }
};

#if defined(Q_OS_WIN)
using Microsoft::WRL::ComPtr;
constexpr UINT kSingleMip{1U};
constexpr UINT kSingleSample{1U};

struct DeviceSubmissionTracker
{
    inline static std::atomic<quint64> m_epoch{0U};
    inline static thread_local ID3D11DeviceContext* m_context{};
    inline static thread_local quint64 m_flushedEpoch{};
};

const QRhiD3D11NativeHandles* d3dHandles(QRhi* rhi)
{
    return rhi && rhi->backend() == QRhi::D3D11
        ? static_cast<const QRhiD3D11NativeHandles*>(rhi->nativeHandles()) : nullptr;
}

// Decoder arrays may allow only one slice per SRV. Validate both planes
// before importing the borrowed texture into QRhi.
bool acceptsArrayView(ID3D11Device* device, const TextureInfo& info, UINT count)
{
    if (!info.m_nativeTexture)
        return false;
    // D3D11_BIND_DECODER explicitly forbids multi-slice SRVs.
    if (count > kSingleSlice)
    {
        D3D11_TEXTURE2D_DESC texture{};
        static_cast<ID3D11Texture2D*>(info.m_nativeTexture)->GetDesc(&texture);
        if (texture.BindFlags & D3D11_BIND_DECODER)
            return false;
    }
    const bool p010{info.m_nativeFormat == NativePixelFormat::P010};
    const DXGI_FORMAT formats[]{p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM,
        p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM};
    for (const DXGI_FORMAT format : formats)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = format;
        desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray.MipLevels = kSingleMip;
        desc.Texture2DArray.ArraySize = count;
        ComPtr<ID3D11ShaderResourceView> view{};
        if (FAILED(device->CreateShaderResourceView(static_cast<ID3D11Texture2D*>(info.m_nativeTexture),
                &desc, view.GetAddressOf())))
            return false;
    }
    return true;
}

bool deviceRemoved(QRhi* rhi)
{
    const QRhiD3D11NativeHandles* handles{d3dHandles(rhi)};
    return handles && (!handles->dev || static_cast<ID3D11Device*>(handles->dev)->GetDeviceRemovedReason() != S_OK);
}

void flushD3dContext(QRhi* device)
{
    const QRhiD3D11NativeHandles* handles{d3dHandles(device)};
    if (handles && handles->context)
        static_cast<ID3D11DeviceContext*>(handles->context)->Flush();
}

void flushContextForRecycle(QRhi* device)
{
    const QRhiD3D11NativeHandles* handles{d3dHandles(device)};
    if (!handles || !handles->context)
        return;
    ID3D11DeviceContext* context{static_cast<ID3D11DeviceContext*>(handles->context)};
    const quint64 epoch{DeviceSubmissionTracker::m_epoch.load(std::memory_order_acquire)};
    // Flush submits the entire immediate context. Delegates destroyed in one
    // scene graph sync can share that single submission before retiring leases.
    if (DeviceSubmissionTracker::m_context == context && DeviceSubmissionTracker::m_flushedEpoch == epoch)
        return;
    context->Flush();
    DeviceSubmissionTracker::m_context = context;
    DeviceSubmissionTracker::m_flushedEpoch = epoch;
}
#else
bool deviceRemoved(QRhi*) { return false; }
#endif

void recycleFrameResources(VideoItem::FrameRecycler& recycler, VideoFrame& frame)
{
    if (!recycler)
        return;
    if (frame.owner)
        recycler(std::move(frame.owner));
    if (frame.gpuFrame.frameLease)
    {
        std::shared_ptr<const void> lease{std::move(frame.gpuFrame.frameLease)};
        recycler(std::const_pointer_cast<void>(lease));
    }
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

// A completed snapshot can outlive its delegate and renderer. It owns only
// the single-slice texture and presentation metadata, never a decoder lease.
struct VideoItem::SnapshotSlot
{
    mutable std::mutex m_mutex{};
    VideoFrame m_frame{};
    TextureInfo m_info{};
#if defined(Q_OS_WIN)
    ComPtr<ID3D11Texture2D> m_texture{};
#endif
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
    ~VideoItemRenderer() override
    {
        resetPipeline();
        releaseRhiResource(m_vertices);
        releaseRhiResource(m_uniforms);
        releaseRhiResource(m_sampler);
    }

signals:
    void backendChanged(const QString& name);
    void renderStateChanged(quint64 revision, bool imported, quint64 rendered, bool released);

private:
    void initialize(QRhiCommandBuffer* cb) override;
    void synchronize(QQuickRhiItem* item) override;
    void render(QRhiCommandBuffer* cb) override;
    struct PlaneBindings
    {
        std::array<std::unique_ptr<QRhiTexture>, kPlanarCount> m_textures{};
        std::unique_ptr<QRhiShaderResourceBindings> m_bindings{};
    };
    bool createBindings(PlaneBindings& view, PixelFormat format, const QSize& size, int slice);
    bool createPipeline(const QSize& size, PixelFormat format, TextureInfo info = {});
    bool prepareCpuFrame(QRhiResourceUpdateBatch* updates);
    bool prepareGpuFrame();
#if defined(Q_OS_WIN)
    bool ensureSnapshotTexture(ID3D11Device* device, const GpuVideoFrame& frame,
        ComPtr<ID3D11Texture2D>& outTexture);
#endif
    void releaseBindings();
    void resetPipeline();
    void onFrameSwapped();
    void recycleFinalLeases();
    void retireLease(std::shared_ptr<const void>& lease);
    void updateUniforms(QRhiResourceUpdateBatch* updates, const QSize& viewport) const;

    QRhi* m_device{};
    QQuickWindow* m_window{};
    QMetaObject::Connection m_frameSwappedConnection{};
    quint64 m_revision{};
    VideoFrame m_frame{};
    std::shared_ptr<VideoItem::SnapshotSlot> m_slot{};
#if defined(Q_OS_WIN)
    ComPtr<ID3D11Texture2D> m_captureTexture{};
#endif
    std::shared_ptr<const void> m_currentLease{};
    using LeaseBatch = std::vector<std::shared_ptr<const void>>;
    LeaseBatch m_retiredLeases{};
    VideoItem::FrameRecycler m_recycleFrame{};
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
    std::array<QByteArray, kPlanarCount> m_packedPlanes{};
    std::unique_ptr<QRhiGraphicsPipeline> m_pipeline{};
    const std::shared_ptr<std::atomic<quint64>> m_renderedFrames;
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
    releaseRhiResource(m_pipeline);
    m_packedPlanes = {};
    m_imported = {};
    m_dirty = true;
}

void VideoItemRenderer::resetPipeline()
{
    disconnect(m_frameSwappedConnection);
    m_frameSwappedConnection = {};
    m_window = nullptr;
    releaseBindings();
    m_frame = {};
    m_slot.reset();
#if defined(Q_OS_WIN)
    m_captureTexture.Reset();
#endif
    m_clearPending = false;
    // A removed delegate will no longer receive a swap notification. Its
    // last submitted frame must also be retired outside scene graph sync.
    retireLease(m_currentLease);
    if (!m_retiredLeases.empty())
    {
#if defined(Q_OS_WIN)
        if (m_device && !deviceRemoved(m_device))
            flushContextForRecycle(m_device);
#endif
        recycleFinalLeases();
    }
}

void VideoItemRenderer::onFrameSwapped()
{
#if defined(Q_OS_WIN)
    m_captureTexture.Reset();
    if (!m_slot && !m_currentLease && !m_retiredLeases.empty())
    {
        // The last AVFrame can also own the D3D11 decoder. Submit deferred
        // view releases before it goes away, then retire it on Control so
        // the synchronous expose path never waits for decoder destruction.
        flushD3dContext(m_device);
        recycleFinalLeases();
        return;
    }
#endif
    m_retiredLeases.clear();
}

void VideoItemRenderer::recycleFinalLeases()
{
    if (!m_recycleFrame || m_retiredLeases.empty())
    {
        m_retiredLeases.clear();
        return;
    }
    auto batch{std::make_shared<LeaseBatch>()};
    batch->swap(m_retiredLeases);
    m_recycleFrame(std::move(batch));
}

void VideoItemRenderer::retireLease(std::shared_ptr<const void>& lease)
{
    if (!lease)
        return;
    // Offscreen grabs can record successive frames without a swap.
    if (m_retiredLeases.size() >= kMaxRetiredLeases)
        m_retiredLeases.erase(m_retiredLeases.begin());
    m_retiredLeases.push_back(std::move(lease));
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
        releaseBindings();
        m_currentLease.reset();
        m_retiredLeases.clear();
    }
    m_device = rhi();
    if (deviceRemoved(m_device))
        return;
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
    {
        std::lock_guard lock{source->m_mutex};
        if (m_revision == source->m_revision && m_window)
            return;
        m_revision = source->m_revision;
        m_paused = source->m_paused;
        m_recycleFrame = source->m_recycleFrame;
        if (!source->m_slot && !source->m_pendingFrame.valid())
        {
            if (!window->isExposed())
                reset = true;
            else
            {
                // Keep the direct swap connection until the last submitted draw
                // is presented. Defer QRhi resource destruction to render(),
                // because destroying imported D3D11 views during synchronize
                // can block the GUI thread behind the decoder device lock.
                retireLease(m_currentLease);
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
            // A pause-only revision keeps the last submitted slice. The GUI
            // mailbox retains dimensions for bindings, but never a submitted lease.
            if (source->m_pendingFrame.valid() || m_slot != source->m_slot)
            {
                m_clearPending = false;
                m_frame = source->m_pendingFrame;
                source->m_pendingFrame.gpuFrame = {};
            }
            m_slot = source->m_slot;
            static const QMetaMethod gpuSignal{QMetaMethod::fromSignal(&VideoItem::gpuStateChanged)};
            m_notifyLease = m_frame.gpuFrame.frameLease && source->isSignalConnected(gpuSignal);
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

bool VideoItemRenderer::createBindings(PlaneBindings& view, PixelFormat format, const QSize& size, int slice)
{
    const TextureInfo& info{m_imported};
    const bool arrayTexture{info.m_arraySize != 0U};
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
        view.m_textures[plane].reset(arrayTexture
            ? m_device->newTextureArray(planeFormat, static_cast<int>(info.m_arraySize), planeSize)
            : m_device->newTexture(planeFormat, planeSize));
        if (!view.m_textures[plane])
            return false;
        if (m_views.size() > 1U)
            view.m_textures[plane]->setArrayRange(slice, kSingleSlice);
        const QRhiTexture::NativeTexture native{reinterpret_cast<quintptr>(info.m_nativeTexture), 0};
        if (!(info.m_nativeTexture ? view.m_textures[plane]->createFrom(native) : view.m_textures[plane]->create()))
        {
            qWarning() << "Cannot import plane" << plane << planeSize << info.m_arraySize;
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
    const bool arrayTexture{info.m_arraySize != 0U};
    const bool p010{info.m_nativeFormat == NativePixelFormat::P010};
    const bool bgra{format == PixelFormat::Bgra32};
    const bool nv12{format == PixelFormat::Nv12};
    static const QShader vertex{readShader(QStringLiteral(":/shaders/video.vert.qsb"))};
    static const QShader bgraFragment{readShader(QStringLiteral(":/shaders/bgra.frag.qsb"))};
    static const QShader p010Fragment{readShader(QStringLiteral(":/shaders/p010.frag.qsb"))};
    static const QShader nv12Fragment{readShader(QStringLiteral(":/shaders/nv12.frag.qsb"))};
    static const QShader planarFragment{readShader(QStringLiteral(":/shaders/yuv420p.frag.qsb"))};
    static const QShader nv12Array{readShader(QStringLiteral(":/shaders/nv12_array.frag.qsb"))};
    static const QShader p010Array{readShader(QStringLiteral(":/shaders/p010_array.frag.qsb"))};
    const QShader& fragment{arrayTexture ? (p010 ? p010Array : nv12Array)
        : bgra ? bgraFragment : p010 ? p010Fragment : nv12 ? nv12Fragment : planarFragment};
    if (!vertex.isValid() || !fragment.isValid())
    {
        qWarning() << "Missing video shader";
        return false;
    }

    uint32_t viewCount{1U};
#if defined(Q_OS_WIN)
    if (arrayTexture)
    {
        const QRhiD3D11NativeHandles* handles{d3dHandles(m_device)};
        if (!handles || !handles->dev)
            return false;
        ID3D11Device* device{static_cast<ID3D11Device*>(handles->dev)};
        if (!acceptsArrayView(device, info, info.m_arraySize))
        {
            if (!acceptsArrayView(device, info, kSingleSlice))
                return false;
            viewCount = info.m_arraySize;
        }
    }
#endif
    // All slice views have the same binding layout and share one pipeline.
    m_views.resize(viewCount);
    for (uint32_t slice{}; slice < viewCount; ++slice)
    {
        if (!createBindings(m_views[slice], format, size, static_cast<int>(slice)))
        {
            releaseBindings();
            return false;
        }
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
#if defined(Q_OS_WIN)
    const QRhiD3D11NativeHandles* handles{d3dHandles(m_device)};
    if (!handles || !handles->dev || !handles->context)
    {
        qWarning() << "Missing D3D11 native handles";
        return false;
    }
    ID3D11Device* device{static_cast<ID3D11Device*>(handles->dev)};
    const GpuVideoFrame& gpu{m_frame.gpuFrame};
    TextureInfo info{};
    if (gpu.nativeTexture && (gpu.valid() || m_currentLease))
    {
        info = {gpu.nativeTexture, {gpu.codedWidth, gpu.codedHeight}, gpu.arraySize, gpu.nativeFormat};
        if (!m_paused && m_pipeline && m_imported == info)
            return true;
        ComPtr<ID3D11Device> owner{};
        static_cast<ID3D11Texture2D*>(gpu.nativeTexture)->GetDevice(owner.GetAddressOf());
        if (owner.Get() != device)
        {
            qWarning() << "D3D11 video device mismatch";
            return false;
        }
        if (m_paused)
        {
            ComPtr<ID3D11Texture2D> snapshotTexture{};
            if (!ensureSnapshotTexture(device, gpu, snapshotTexture) || !snapshotTexture)
                return false;
            m_captureTexture = snapshotTexture;
            info.m_nativeTexture = snapshotTexture.Get();
            info.m_arraySize = 0U;
        }
    }
    else
    {
        std::lock_guard lock{m_slot->m_mutex};
        if (!m_slot->m_texture || !m_slot->m_info.m_nativeTexture)
            return false;
        ComPtr<ID3D11Device> owner{};
        m_slot->m_texture->GetDevice(owner.GetAddressOf());
        if (owner.Get() != device)
        {
            qWarning() << "D3D11 video device mismatch";
            return false;
        }
        info = m_slot->m_info;
        m_frame = m_slot->m_frame;
    }
    if (!info.m_nativeTexture)
        return false;
    return (m_pipeline && m_imported == info) || createPipeline(info.m_codedSize, PixelFormat::Nv12, info);
#else
    return false;
#endif
}

#if defined(Q_OS_WIN)
bool VideoItemRenderer::ensureSnapshotTexture(ID3D11Device* device, const GpuVideoFrame& frame,
    ComPtr<ID3D11Texture2D>& outTexture)
{
    outTexture.Reset();
    if (!device || !m_slot || frame.codedWidth <= 0 || frame.codedHeight <= 0)
        return false;
    D3D11_TEXTURE2D_DESC desired{};
    desired.Width = static_cast<UINT>(frame.codedWidth);
    desired.Height = static_cast<UINT>(frame.codedHeight);
    desired.MipLevels = kSingleMip;
    desired.ArraySize = kSingleSlice;
    desired.Format = frame.nativeFormat == NativePixelFormat::P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    desired.SampleDesc.Count = kSingleSample;
    desired.Usage = D3D11_USAGE_DEFAULT;
    desired.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // Paused captures reuse the slot texture across seeks while dimensions
    // and format match. Validate and publish the shared reference under the
    // slot lock so a later render pass can never observe a cleared texture.
    {
        std::lock_guard lock{m_slot->m_mutex};
        if (m_slot->m_texture)
        {
            D3D11_TEXTURE2D_DESC existing{};
            m_slot->m_texture->GetDesc(&existing);
            ComPtr<ID3D11Device> owner{};
            m_slot->m_texture->GetDevice(owner.GetAddressOf());
            if (owner.Get() == device && existing.Width == desired.Width && existing.Height == desired.Height
                && existing.Format == desired.Format && existing.ArraySize == desired.ArraySize)
            {
                outTexture = m_slot->m_texture;
                return outTexture != nullptr;
            }
        }
    }
    ComPtr<ID3D11Texture2D> texture{};
    if (FAILED(device->CreateTexture2D(&desired, nullptr, texture.GetAddressOf())))
        return false;
    {
        std::lock_guard lock{m_slot->m_mutex};
        m_slot->m_texture = texture;
        m_slot->m_info = {};
        outTexture = texture;
    }
    return outTexture != nullptr;
}
#endif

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
        // The shader indexes relative to the first slice of its SRV.
        const float slice{m_imported.m_arraySize && m_views.size() == 1U
            ? static_cast<float>(m_frame.gpuFrame.arraySlice) : 0.0F};
        VideoGeometry::buildTextureBounds({m_frame.width, m_frame.height}, m_imported.m_codedSize, slice, uniforms);
    }
    updates->updateDynamicBuffer(m_uniforms.get(), 0, sizeof(uniforms), &uniforms);
}

void VideoItemRenderer::render(QRhiCommandBuffer* cb)
{
    const QElapsedTimer renderTimer{startRenderTimer()};
    if (deviceRemoved(rhi()))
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
        releaseBindings();
        m_frame = {};
        m_slot.reset();
#if defined(Q_OS_WIN)
        m_captureTexture.Reset();
#endif
    }
    if (!m_vertices || m_device != rhi())
        initialize(cb);
    const QSize size{renderTarget()->pixelSize()};
    QRhiResourceUpdateBatch* updates{rhi()->nextResourceUpdateBatch()};
    bool draw{m_pipeline && !m_dirty};
    if (m_dirty && m_vertices)
        draw = m_slot ? prepareGpuFrame() : m_frame.valid() && prepareCpuFrame(updates);
    if (draw)
        updateUniforms(updates, size);

    GpuVideoFrame& gpu{m_frame.gpuFrame};
#if defined(Q_OS_WIN)
    const QRhiD3D11NativeHandles* captureHandles{d3dHandles(m_device)};
    const bool capture{draw && m_paused && gpu.nativeTexture && m_imported.m_nativeTexture
        && m_captureTexture.Get() && captureHandles && captureHandles->context};
#else
    const bool capture{draw && m_paused && gpu.nativeTexture};
#endif
    QRhiCommandBuffer::BeginPassFlags flags{};
    if (capture)
        flags |= QRhiCommandBuffer::ExternalContent;
    cb->beginPass(renderTarget(), Qt::black, {kClearDepth, 0}, updates, flags);
#if defined(Q_OS_WIN)
    if (capture)
    {
        if (m_captureTexture && m_imported.m_nativeTexture)
        {
            const QElapsedTimer captureTimer{startRenderTimer()};
            ID3D11DeviceContext* context{static_cast<ID3D11DeviceContext*>(captureHandles->context)};
            cb->beginExternal();
            context->CopySubresourceRegion(m_captureTexture.Get(), 0, 0, 0, 0,
                static_cast<ID3D11Texture2D*>(gpu.nativeTexture),
                D3D11CalcSubresource(0, gpu.arraySlice, kSingleMip), nullptr);
            cb->endExternal();
            VideoItem::recordTiming(VideoItem::TimingKind::SnapshotCapture, captureTimer);
        }
    }
#endif
    if (draw)
    {
        m_dirty = false;
        cb->setGraphicsPipeline(m_pipeline.get());
        cb->setViewport(QRhiViewport{0, 0, float(size.width()), float(size.height())});
        const uint32_t viewIndex{m_views.size() > 1U ? gpu.arraySlice : 0U};
        cb->setShaderResources(m_views[viewIndex].m_bindings.get());
        const QRhiCommandBuffer::VertexInput input{m_vertices.get(), 0};
        cb->setVertexInput(0, 1, &input);
        cb->draw(kVertexCount);
    }
    cb->endPass();

    // Do not return a DPB slice while a recorded draw or snapshot still
    // references it. The direct swap callback runs on this render thread.
    if (draw)
    {
        if (gpu.frameLease)
        {
            retireLease(m_currentLease);
            m_currentLease = std::move(gpu.frameLease);
        }
        if (!m_imported.m_arraySize)
            retireLease(m_currentLease);
        if (capture)
        {
            gpu = {};
            std::lock_guard lock{m_slot->m_mutex};
            m_slot->m_frame = m_frame;
            m_slot->m_info = m_imported;
        }
    }
    else if (gpu.frameLease)
    {
        retireLease(gpu.frameLease);
        gpu = {};
    }
#if defined(Q_OS_WIN)
    DeviceSubmissionTracker::m_epoch.fetch_add(1U, std::memory_order_release);
#endif
    const quint64 rendered{draw ? m_renderedFrames->fetch_add(1U, std::memory_order_relaxed) + 1U : 0U};
    if (m_notifyLease || m_notifyGpuState || (!draw && m_slot) || (draw && rendered % kRenderedSignalStride == 0U))
        emit renderStateChanged(m_revision, draw && m_imported.m_nativeTexture, rendered, m_notifyLease);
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
    bool accepted{true};
    VideoFrame retired{};
    FrameRecycler recycler{};
    {
        std::lock_guard lock{m_mutex};
        recycler = m_recycleFrame;
        if (!m_paneActive || (m_paused && !m_acceptPausedSeekFrame && (m_slot || m_pendingFrame.valid())))
        {
            accepted = false;
            retired = std::move(frame);
        }
        else
        {
            const bool replaceSnapshot{std::exchange(m_acceptPausedSeekFrame, false)};
            if (frame.gpuFrame.valid())
            {
                // A previous snapshot may still be in flight on the render thread.
                // Resuming playback replaces the slot and releases its texture;
                // paused seek frames share the same sized texture by reference.
                if (!m_slot || replaceSnapshot || (m_snapshotPendingReset && !m_paused))
                {
                    std::shared_ptr<SnapshotSlot> next{std::make_shared<SnapshotSlot>()};
                    if (replaceSnapshot && m_slot)
                    {
#if defined(Q_OS_WIN)
                        // Share one snapshot texture without stealing ownership
                        // from the previous slot.
                        std::lock_guard slotLock{m_slot->m_mutex};
                        next->m_texture = m_slot->m_texture;
#endif
                    }
                    m_slot = std::move(next);
                }
                m_snapshotPendingReset = false;
                notifyGpuState = !m_pendingFrame.gpuFrame.frameLease;
            }
            else
            {
                m_slot.reset();
                notifyGpuState = std::exchange(m_gpuZeroCopyActive, false)
                    || m_pendingFrame.gpuFrame.frameLease != nullptr;
            }
            std::swap(frame, m_pendingFrame);
            retired = std::move(frame);
            ++m_revision;
        }
    }
    recycleFrameResources(recycler, retired);
    if (!accepted)
        return;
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

void VideoItem::setFrameRecycler(FrameRecycler recycler)
{
    std::lock_guard lock{m_mutex};
    m_recycleFrame = std::move(recycler);
    ++m_revision;
}

void VideoItem::setPaneActive(bool active)
{
    {
        std::lock_guard lock{m_mutex};
        if (m_paneActive == active)
            return;
        m_paneActive = active;
        if (active)
            return;
    }
    clear();
}

void VideoItem::setPausedSnapshot(bool paused)
{
    {
        std::lock_guard lock{m_mutex};
        if (m_paused == paused)
            return;
        m_paused = paused;
        m_acceptPausedSeekFrame = false;
        if (!paused)
            m_snapshotPendingReset = true;
        ++m_revision;
    }
    publishFrame();
}

void VideoItem::preparePausedSeekFrame()
{
    std::lock_guard lock{m_mutex};
    // Leave the previous image on screen until the controller delivers the
    // matching epoch. It can no longer be saved as the current paused frame.
    m_acceptPausedSeekFrame = m_paused;
}

VideoItem::PausedFrame VideoItem::completedSnapshot(const std::shared_ptr<SnapshotSlot>& slot)
{
    if (!slot)
        return {};
    std::lock_guard lock{slot->m_mutex};
    if (!slot->m_info.m_nativeTexture)
        return {};
    return {slot->m_frame, slot};
}

VideoItem::PausedFrame VideoItem::pausedFrame() const
{
    std::lock_guard lock{m_mutex};
    if (!m_paused || m_acceptPausedSeekFrame)
        return {};
    if (m_slot)
        return completedSnapshot(m_slot);
    if (!m_pendingFrame.valid() || m_pendingFrame.gpuFrame.frameLease)
        return {};
    return {m_pendingFrame, {}};
}

void VideoItem::restorePausedFrame(const PausedFrame& saved)
{
    const PausedFrame ready{saved.slot ? completedSnapshot(saved.slot) : saved};
    if (!ready.slot && (!ready.frame.valid() || ready.frame.gpuFrame.frameLease))
        return;
    {
        std::lock_guard lock{m_mutex};
        if (!m_paused || m_acceptPausedSeekFrame || !m_paneActive || m_pendingFrame.gpuFrame.frameLease)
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
        if (!m_paused || m_acceptPausedSeekFrame || !m_slot)
            return {};
        // If synchronize already ran, only the slot follows the in-flight render.
        capture = {std::exchange(m_pendingFrame, {}), std::exchange(m_slot, {})};
        ++m_revision;
    }
    if (capture.publication.gpuFrame.frameLease)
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
        if (!m_paused || m_acceptPausedSeekFrame || !m_paneActive)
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
    FrameRecycler recycler{};
    bool gpuStateWasActive{};
    {
        std::lock_guard lock{m_mutex};
        std::swap(previous, m_pendingFrame);
        recycler = m_recycleFrame;
        m_slot.reset();
        gpuStateWasActive = std::exchange(m_gpuZeroCopyActive, false) || previous.gpuFrame.frameLease != nullptr;
        ++m_revision;
    }
    // Clearing a layout can release many large FFmpeg buffers at once.
    // Both CPU owners and unconsumed GPU leases retire on Control.
    recycleFrameResources(recycler, previous);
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
    return m_pendingFrame.gpuFrame.frameLease != nullptr;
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
