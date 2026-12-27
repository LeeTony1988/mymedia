#include "video_item.h"
#include <mymedia/engine/video_converter.h>
#include <rhi/qrhi.h>
#include <rhi/qshader.h>
#include <QFile>
#include <array>
#include <cstring>
#include <memory>
#include <utility>
#include "video_geometry.h"

using mymedia::engine::PixelFormat;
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
        const auto countFrame{[item] {
            ++item->m_renderedFrames;
            emit item->renderedFramesChanged();
        }};
        connect(this, &VideoItemRenderer::backendChanged, item, updateBackend, Qt::QueuedConnection);
        connect(this, &VideoItemRenderer::frameDrawn, item, countFrame, Qt::QueuedConnection);
    }
signals:
    void backendChanged(const QString& name);
    void frameDrawn();

private:
    void initialize(QRhiCommandBuffer* cb) override;
    void synchronize(QQuickRhiItem* item) override;
    void render(QRhiCommandBuffer* cb) override;
    bool createPipeline(const QSize& size, bool nv12);
    bool prepareFrame(QRhiResourceUpdateBatch* updates);
    void resetPipeline();

    QRhi* m_device{};
    quint64 m_revision{};
    VideoFrame m_frame{};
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
    VideoFrame next{};
    {
        std::lock_guard lock{source->m_mutex};
        if (m_revision == source->m_revision)
            return;
        m_revision = source->m_revision;
        next = source->m_pendingFrame;
    }
    m_frame = std::move(next);
    m_dirty = true;
}

bool VideoItemRenderer::createPipeline(const QSize& size, bool nv12)
{
    resetPipeline();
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
        if (!m_textures[plane]->create())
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
    const QSize size{m_frame.width, m_frame.height};
    if (!m_pipeline || m_textures.front()->pixelSize() != size || nv12 != (m_textures.back() == nullptr))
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
    const bool draw{m_vertices && m_frame.valid() && prepareFrame(updates)};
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
        emit frameDrawn();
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
        std::swap(frame, m_pendingFrame);
        ++m_revision;
    }
    if (!m_updateScheduled.exchange(true))
        QMetaObject::invokeMethod(this, &VideoItem::publishFrame, Qt::QueuedConnection);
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
    {
        std::lock_guard lock{m_mutex};
        std::swap(previous, m_pendingFrame);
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

#include "video_item.moc"
