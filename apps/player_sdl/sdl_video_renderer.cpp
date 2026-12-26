#include "sdl_video_renderer.h"
#include <algorithm>
#include <string>

namespace mymedia
{
using base::Status;

namespace
{
constexpr double kMaxInitialWindowScale{1.0};
constexpr double kMaxInitialWindowWidth{1280.0};
constexpr double kMaxInitialWindowHeight{720.0};
constexpr int kFirstSupportedRendererDriver{-1};
constexpr Uint8 kClearColorBlack{0};
constexpr Uint8 kClearColorOpaqueAlpha{255};
} // namespace

SdlVideoRenderer::~SdlVideoRenderer()
{
    close();
}

void SdlVideoRenderer::close()
{
    if (m_texture)
    {
        SDL_DestroyTexture(m_texture);
        m_texture = nullptr;
    }
    if (m_renderer)
    {
        SDL_DestroyRenderer(m_renderer);
        m_renderer = nullptr;
    }
    if (m_window)
    {
        SDL_DestroyWindow(m_window);
        m_window = nullptr;
    }
    m_width = 0;
    m_height = 0;
    m_format = 0;
}

Status SdlVideoRenderer::open(int width, int height)
{
    close();
    if (width <= 0 || height <= 0)
        return Status::Error(base::ErrorCode::InvalidArgument, "Video dimensions must be positive");

    const double scale{std::min({kMaxInitialWindowScale, kMaxInitialWindowWidth / width, kMaxInitialWindowHeight / height})};
    m_window = SDL_CreateWindow("MyMedia", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, int(width * scale), int(height * scale), SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!m_window)
        return Status::Error(base::ErrorCode::OpenFailed, SDL_GetError());
    m_renderer = SDL_CreateRenderer(m_window, kFirstSupportedRendererDriver, 0);
    if (!m_renderer)
    {
        const std::string error{SDL_GetError()};
        close();
        return Status::Error(base::ErrorCode::OpenFailed, error);
    }
    SDL_SetRenderDrawColor(m_renderer, kClearColorBlack, kClearColorBlack, kClearColorBlack, kClearColorOpaqueAlpha);
    return Status::Ok();
}

void SdlVideoRenderer::setWindowTitle(const std::string& title)
{
    if (m_window)
        SDL_SetWindowTitle(m_window, title.c_str());
}

void SdlVideoRenderer::onVideoFrame(engine::VideoFrame frame)
{
    std::lock_guard lock{m_mutex};
    m_latest = std::move(frame);
    m_dirty = true;
}

Status SdlVideoRenderer::renderLatest(bool redraw)
{
    engine::VideoFrame frame{};
    {
        std::lock_guard lock{m_mutex};
        if (m_dirty)
        {
            frame = std::move(m_latest);
            m_dirty = false;
        }
    }
    if (frame.valid())
    {
        if (frame.format != engine::PixelFormat::Yuv420p && frame.format != engine::PixelFormat::Nv12)
        {
            engine::VideoFrame converted{};
            Status status{m_converter.convert(frame, engine::PixelFormat::Yuv420p, converted)};
            if (!status.ok())
                return status;
            frame = std::move(converted);
        }
        const Uint32 format{frame.format == engine::PixelFormat::Nv12 ? SDL_PIXELFORMAT_NV12 : SDL_PIXELFORMAT_IYUV};
        if (frame.format == engine::PixelFormat::Yuv420p)
        {
            const int chromaWidth{(frame.width + 1) / 2};
            if (!frame.data[0] || !frame.data[1] || !frame.data[2] || frame.linesize[0] < frame.width || frame.linesize[1] < chromaWidth || frame.linesize[2] < chromaWidth)
                return Status::Error(base::ErrorCode::InvalidArgument, "Invalid video frame planes");
        }
        else if (frame.format == engine::PixelFormat::Nv12)
        {
            const int chromaWidth{(frame.width + 1) / 2};
            if (!frame.data[0] || !frame.data[1] || frame.linesize[0] < frame.width || frame.linesize[1] < chromaWidth * 2)
                return Status::Error(base::ErrorCode::InvalidArgument, "Invalid video frame planes");
        }
        if (format != m_format || m_width != frame.width || m_height != frame.height)
        {
            SDL_Texture* nextTexture{SDL_CreateTexture(m_renderer, format, SDL_TEXTUREACCESS_STREAMING, frame.width, frame.height)};
            if (!nextTexture)
                return Status::Error(base::ErrorCode::OpenFailed, SDL_GetError());
            if (m_texture)
                SDL_DestroyTexture(m_texture);
            m_texture = nextTexture;
            m_width = frame.width;
            m_height = frame.height;
            m_format = format;
        }
        const std::array<const uint8_t*, engine::kMaxVideoPlanes>& data{frame.data};
        const std::array<int, engine::kMaxVideoPlanes>& pitch{frame.linesize};
        const int ret{format == SDL_PIXELFORMAT_NV12 ? SDL_UpdateNVTexture(m_texture, nullptr, data[0], pitch[0], data[1], pitch[1]) : SDL_UpdateYUVTexture(m_texture, nullptr, data[0], pitch[0], data[1], pitch[1], data[2], pitch[2])};
        if (ret < 0)
            return Status::Error(base::ErrorCode::InternalError, SDL_GetError());
    }
    else if (!redraw || !m_texture)
        return Status::Ok();
    int w{0}, h{0};
    if (SDL_GetRendererOutputSize(m_renderer, &w, &h) < 0)
        return Status::Error(base::ErrorCode::InternalError, SDL_GetError());
    const double scale{std::min(double(w) / m_width, double(h) / m_height)};
    SDL_Rect dst{0, 0, int(m_width * scale), int(m_height * scale)};
    dst.x = (w - dst.w) / 2;
    dst.y = (h - dst.h) / 2;
    if (SDL_RenderClear(m_renderer) < 0 || SDL_RenderCopy(m_renderer, m_texture, nullptr, &dst) < 0)
        return Status::Error(base::ErrorCode::InternalError, SDL_GetError());
    SDL_RenderPresent(m_renderer);
    if (frame.valid())
        ++m_rendered;
    return Status::Ok();
}
} // namespace mymedia
