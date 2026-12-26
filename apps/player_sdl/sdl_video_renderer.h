#ifndef MYMEDIA_PLAYER_SDL_SDL_VIDEO_RENDERER_H
#define MYMEDIA_PLAYER_SDL_SDL_VIDEO_RENDERER_H

#include <SDL2/SDL.h>
#include <mymedia/engine/interfaces.h>
#include <mymedia/engine/video_converter.h>
#include <mutex>
#include <string>

namespace mymedia
{
class SdlVideoRenderer final : public engine::IVideoSink
{
public:
    ~SdlVideoRenderer() override;
    base::Status open(int width, int height);
    void setWindowTitle(const std::string& title);
    void onVideoFrame(engine::VideoFrame frame) override;
    base::Status renderLatest(bool redraw = false);

    uint64_t renderedFrames() const
    {
        return m_rendered;
    }

private:
    void close();

    std::mutex m_mutex{};
    engine::VideoFrame m_latest{};
    bool m_dirty{false};
    engine::VideoConverter m_converter{};
    SDL_Window* m_window{nullptr};
    SDL_Renderer* m_renderer{nullptr};
    SDL_Texture* m_texture{nullptr};
    int m_width{0};
    int m_height{0};
    Uint32 m_format{0};
    uint64_t m_rendered{0};
};
} // namespace mymedia

#endif // MYMEDIA_PLAYER_SDL_SDL_VIDEO_RENDERER_H
