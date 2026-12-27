#include "video_item.h"
#include <mymedia/engine/video_converter.h>
#include <rhi/qrhi.h>
#include <rhi/qshader.h>
#include <QFile>
#include <array>
#include <cstring>
#include <memory>
#include <utility>
#if defined(Q_OS_WIN)
#include <rhi/qrhi_platform.h>
#include <d3d11.h>
#include <wrl/client.h>
#endif
#include "video_geometry.h"

using mymedia::engine::PixelFormat;
using mymedia::engine::GpuVideoFrame;
using mymedia::engine::VideoFrame;
using VideoGeometry::VideoUniforms;

namespace
{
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

bool uploadPlane(QRhiResourceUpdateBatch* updates, QRhiTexture* texture, const VideoFrame& frame, int plane)
{
    const QSize size{texture->pixelSize()};
    const qint64 stride{frame.linesize[plane]};
    const int bytesPerPixel{texture->format() == QRhiTexture::RG8 ? kInterleavedBytes : 1};
    const qint64 rowBytes{qint64(size.width()) * bytesPerPixel};
    const uint8_t* source{frame.data[plane]};
    if (!source || std::abs(stride) < rowBytes)
        return false;

    QRhiTextureSubresourceUploadDescription sub{};
    sub.setSourceSize(size);
    if (stride == rowBytes)
    {
        sub.setData(QByteArray{reinterpret_cast<const char*>(source), static_cast<qsizetype>(rowBytes * size.height())});
    }
    else
    {
        QByteArray packed{static_cast<qsizetype>(rowBytes * size.height()), Qt::Uninitialized};
        for (int row{0}; row < size.height(); ++row)
            std::memcpy(packed.data() + row * rowBytes, source + row * stride, static_cast<std::size_t>(rowBytes));
        sub.setData(packed);
    }
    updates->uploadTexture(texture, QRhiTextureUploadDescription{QRhiTextureUploadEntry{0, 0, sub}});
    return true;
}
} // namespace

// Shared with the item so a scene graph rebuild can redisplay a paused frame.
// Only the render thread reuses a texture. A pause before sync gets a fresh one.
struct VideoItem::Snapshot
{
#if defined(Q_OS_WIN)
    Microsoft::WRL::ComPtr<ID3D11Device> m_device{};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_texture{};
    QSize m_size{};

    static std::shared_ptr<Snapshot> capture(const GpuVideoFrame& frame, std::shared_ptr<Snapshot> target)
    {
        if (!frame.valid() || frame.format != PixelFormat::Nv12)
            return {};
        ID3D11Texture2D* source{static_cast<ID3D11Texture2D*>(frame.textureHandle)};
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        const UINT width{static_cast<UINT>(frame.width)};
        const UINT height{static_cast<UINT>(frame.height)};
        if (desc.Format != DXGI_FORMAT_NV12 || desc.MipLevels != 1 || frame.subresourceIndex >= desc.ArraySize
            || width > desc.Width || height > desc.Height || width % kChromaSubsample || height % kChromaSubsample)
            return {};
        Microsoft::WRL::ComPtr<ID3D11Device> device{};
        source->GetDevice(device.GetAddressOf());
        const QSize size{frame.width, frame.height};
        if (!target || target->m_device.Get() != device.Get() || target->m_size != size)
        {
            target = std::make_shared<Snapshot>();
            target->m_device = device;
            target->m_size = size;
            desc.Width = width;
            desc.Height = height;
            desc.ArraySize = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = 0;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, target->m_texture.GetAddressOf())))
                return {};
        }
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
        device->GetImmediateContext(context.GetAddressOf());
        // Decoder array slices can include extra rows for alignment.
        const D3D11_BOX visible{0, 0, 0, width, height, 1};
        context->CopySubresourceRegion(target->m_texture.Get(), 0, 0, 0, 0, source, frame.subresourceIndex, &visible);
        return target;
    }

    bool compatible(QRhi* rhi) const
    {
        if (rhi->backend() != QRhi::D3D11)
            return false;
        const QRhiD3D11NativeHandles* handles{static_cast<const QRhiD3D11NativeHandles*>(rhi->nativeHandles())};
        return handles && handles->dev == m_device.Get();
    }

    bool importPlane(QRhiTexture* plane) const
    {
        return plane->createFrom({reinterpret_cast<quintptr>(m_texture.Get()), 0});
    }

    bool readback(VideoFrame& frame) const
    {
        D3D11_TEXTURE2D_DESC desc{};
        m_texture->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging{};
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf())))
            return false;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context{};
        m_device->GetImmediateContext(context.GetAddressOf());
        context->CopyResource(staging.Get(), m_texture.Get());
        const qsizetype rows{m_size.height() + chromaSize(m_size).height()};
        const qsizetype width{m_size.width()};
        auto pixels{std::make_shared<QByteArray>(rows * width, Qt::Uninitialized)};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return false;
        for (qsizetype row{}; row < rows; ++row)
            std::memcpy(pixels->data() + row * width, static_cast<const uint8_t*>(mapped.pData) + row * mapped.RowPitch, width);
        context->Unmap(staging.Get(), 0);
        frame.owner = pixels;
        frame.data[0] = reinterpret_cast<const uint8_t*>(pixels->constData());
        frame.data[1] = frame.data[0] + width * m_size.height();
        frame.linesize[0] = frame.linesize[1] = m_size.width();
        return true;
    }
#else
    static std::shared_ptr<Snapshot> capture(const GpuVideoFrame&, std::shared_ptr<Snapshot>) { return {}; }
    bool compatible(QRhi*) const { return false; }
    bool importPlane(QRhiTexture*) const { return false; }
    bool readback(VideoFrame&) const { return false; }
#endif
};

class VideoItemRenderer final : public QObject, public QQuickRhiItemRenderer
{
    Q_OBJECT
public:
    explicit VideoItemRenderer(VideoItem* item)
    {
        const auto updateBackend{[item](const QString& name) {
            if (item->m_backend == name)
                return;
            item->m_backend = name;
            emit item->rhiBackendNameChanged();
        }};
        const auto countFrame{[item](quint64 revision, bool imported) {
            bool changed{};
            {
                std::lock_guard lock{item->m_mutex};
                if (item->m_revision == revision)
                    changed = std::exchange(item->m_gpuZeroCopyActive, imported) != imported;
            }
            if (changed)
                emit item->gpuStateChanged();
            ++item->m_renderedFrames;
            emit item->renderedFramesChanged();
        }};
        connect(this, &VideoItemRenderer::backendChanged, item, updateBackend, Qt::QueuedConnection);
        connect(this, &VideoItemRenderer::frameDrawn, item, countFrame, Qt::QueuedConnection);
        connect(this, &VideoItemRenderer::leaseReleased, item, &VideoItem::gpuStateChanged, Qt::QueuedConnection);
    }
signals:
    void backendChanged(const QString& name);
    void frameDrawn(quint64 revision, bool imported);
    void leaseReleased();

private:
    void initialize(QRhiCommandBuffer* cb) override;
    void synchronize(QQuickRhiItem* item) override;
    void render(QRhiCommandBuffer* cb) override;
    bool createPipeline(const QSize& size, bool nv12, std::shared_ptr<VideoItem::Snapshot> snapshot = {});
    bool prepareFrame(QRhiResourceUpdateBatch* updates);
    void resetPipeline();

    QRhi* m_device{};
    quint64 m_revision{};
    VideoFrame m_frame{};
    std::shared_ptr<VideoItem::Snapshot> m_snapshot{};
    std::shared_ptr<VideoItem::Snapshot> m_imported{};
    bool m_dirty{false};
    mymedia::engine::VideoConverter m_converter{};
    QVector<quint32> m_passFormat{};
    std::unique_ptr<QRhiBuffer> m_vertices{};
    std::unique_ptr<QRhiBuffer> m_uniforms{};
    std::unique_ptr<QRhiSampler> m_sampler{};
    std::array<std::unique_ptr<QRhiTexture>, kPlanarCount> m_textures{};
    std::unique_ptr<QRhiShaderResourceBindings> m_bindings{};
    std::unique_ptr<QRhiGraphicsPipeline> m_pipeline{};
};

void VideoItemRenderer::resetPipeline()
{
    m_pipeline.reset();
    m_bindings.reset();
    m_textures = {};
    m_imported.reset();
    m_dirty = true;
}

void VideoItemRenderer::initialize(QRhiCommandBuffer* cb)
{
    const QVector<quint32> format{renderTarget()->renderPassDescriptor()->serializedFormat()};
    if (m_passFormat != format)
    {
        resetPipeline();
        m_passFormat = format;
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
    VideoItem* source{static_cast<VideoItem*>(item)};
    bool released{};
    {
        std::lock_guard lock{source->m_mutex};
        if (m_revision == source->m_revision)
            return;
        m_revision = source->m_revision;
        if (source->m_pendingFrame.gpuFrame.valid())
        {
            source->captureSnapshotLocked(true);
            released = true;
        }
        m_frame = source->m_pendingFrame;
        m_snapshot = source->m_snapshot;
    }
    if (released)
        emit leaseReleased();
    m_dirty = true;
}

bool VideoItemRenderer::createPipeline(const QSize& size, bool nv12, std::shared_ptr<VideoItem::Snapshot> snapshot)
{
    resetPipeline();
    m_imported = std::move(snapshot);
    const QShader vertex{readShader(QStringLiteral(":/shaders/video.vert.qsb"))};
    const QShader fragment{readShader(nv12 ? QStringLiteral(":/shaders/nv12.frag.qsb") : QStringLiteral(":/shaders/yuv420p.frag.qsb"))};
    if (!vertex.isValid() || !fragment.isValid())
        return false;

    using Binding = QRhiShaderResourceBinding;
    QList<Binding> bindings{Binding::uniformBuffer(kUniformBinding, Binding::VertexStage | Binding::FragmentStage, m_uniforms.get())};
    const int planes{nv12 ? kSemiPlanarCount : kPlanarCount};
    for (int plane{0}; plane < planes; ++plane)
    {
        const QRhiTexture::Format format{nv12 && plane != 0 ? QRhiTexture::RG8 : QRhiTexture::R8};
        m_textures[plane].reset(m_device->newTexture(format, plane == 0 ? size : chromaSize(size)));
        if (!(m_imported ? m_imported->importPlane(m_textures[plane].get()) : m_textures[plane]->create()))
            return false;
        bindings.append(Binding::sampledTexture(kTextureBindingBase + plane, Binding::FragmentStage, m_textures[plane].get(), m_sampler.get()));
    }
    m_bindings.reset(m_device->newShaderResourceBindings());
    m_bindings->setBindings(bindings.cbegin(), bindings.cend());
    if (!m_bindings->create())
        return false;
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

bool VideoItemRenderer::prepareFrame(QRhiResourceUpdateBatch* updates)
{
    if (!m_dirty && m_pipeline)
        return true;
    const QSize size{m_frame.width, m_frame.height};
    if (m_snapshot)
    {
        if (m_snapshot->compatible(m_device)
            && ((m_pipeline && m_imported == m_snapshot) || createPipeline(size, true, m_snapshot)))
        {
            m_dirty = false;
            return true;
        }
        if (!m_snapshot->readback(m_frame))
            return false;
    }
    if (m_frame.format != PixelFormat::Yuv420p && m_frame.format != PixelFormat::Nv12)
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
    if (!m_pipeline || m_imported || m_textures.front()->pixelSize() != size || nv12 != (m_textures.back() == nullptr))
    {
        if (!createPipeline(size, nv12))
        {
            qWarning() << "Could not initialize video pipeline for" << size;
            return false;
        }
    }
    const int planes{nv12 ? kSemiPlanarCount : kPlanarCount};
    for (int plane{0}; plane < planes; ++plane)
    {
        if (!uploadPlane(updates, m_textures[plane].get(), m_frame, plane))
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
    const QSize size{renderTarget()->pixelSize()};
    QRhiResourceUpdateBatch* updates{rhi()->nextResourceUpdateBatch()};
    const bool draw{m_vertices && (m_snapshot || m_frame.valid()) && prepareFrame(updates)};
    if (draw)
    {
        VideoUniforms uniforms{};
        VideoGeometry::buildColorRows(m_frame.width, m_frame.height, uniforms);
        uniforms.rect = VideoGeometry::letterboxNdc(size.width(), size.height(), m_frame.width, m_frame.height);
        updates->updateDynamicBuffer(m_uniforms.get(), 0, sizeof(uniforms), &uniforms);
    }
    cb->beginPass(renderTarget(), Qt::black, {1.0F, 0}, updates);
    if (draw)
    {
        cb->setGraphicsPipeline(m_pipeline.get());
        cb->setViewport(QRhiViewport{0, 0, float(size.width()), float(size.height())});
        cb->setShaderResources(m_bindings.get());
        const QRhiCommandBuffer::VertexInput input{m_vertices.get(), 0};
        cb->setVertexInput(0, 1, &input);
        cb->draw(kVertexCount);
    }
    cb->endPass();
    if (draw)
        emit frameDrawn(m_revision, m_imported != nullptr);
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
    {
        std::lock_guard lock{m_mutex};
        if (!m_paneActive || m_paused)
            return;
        if (!frame.gpuFrame.valid())
        {
            m_snapshot.reset();
            m_gpuZeroCopyActive = false;
        }
        std::swap(frame, m_pendingFrame);
        ++m_revision;
    }
    if (!m_updateScheduled.exchange(true))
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

void VideoItem::captureSnapshotLocked(bool reuse)
{
    GpuVideoFrame& gpu{m_pendingFrame.gpuFrame};
    if (window())
    {
        const std::shared_ptr<Snapshot> copy{Snapshot::capture(gpu, reuse ? m_snapshot : nullptr)};
        if (copy)
            m_snapshot = copy;
    }
    gpu = {};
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
    {
        std::lock_guard lock{m_mutex};
        m_paused = paused;
        if (!paused || !m_pendingFrame.gpuFrame.valid())
            return;
        captureSnapshotLocked(false);
        ++m_revision;
    }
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
    emit gpuStateChanged();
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
    {
        std::lock_guard lock{m_mutex};
        std::swap(previous, m_pendingFrame);
        m_snapshot.reset();
        m_gpuZeroCopyActive = false;
        ++m_revision;
    }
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
    return m_renderedFrames;
}

bool VideoItem::gpuZeroCopyActive() const
{
    std::lock_guard lock{m_mutex};
    return m_gpuZeroCopyActive;
}

bool VideoItem::hasGpuLease() const
{
    std::lock_guard lock{m_mutex};
    return m_pendingFrame.gpuFrame.lease != nullptr;
}

#include "video_item.moc"
