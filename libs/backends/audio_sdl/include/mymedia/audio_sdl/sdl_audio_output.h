#ifndef MYMEDIA_AUDIO_SDL_SDL_AUDIO_OUTPUT_H
#define MYMEDIA_AUDIO_SDL_SDL_AUDIO_OUTPUT_H

#include <SDL2/SDL.h>
#include <mymedia/audio_sdl/audio_sdl_exports.h>
#include <mymedia/engine/interfaces.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <thread>
#include <mutex>

namespace mymedia::audio_sdl
{
class MYMEDIA_AUDIO_SDL_API SdlAudioOutput final : public engine::IAudioOutput
{
public:
    SdlAudioOutput();
    ~SdlAudioOutput() override;
    base::Status open(const engine::AudioSpec& spec, ClockUpdateCallback onClockUpdate) override;
    void start() override;
    void stop() override;
    void close() override;
    void setPaused(bool paused) override;
    void setVolume(float volume) override;
    void setMuted(bool muted) override;
    void flush(engine::StreamEpoch newEpoch) override;
    bool pushFrame(engine::AudioFrame frame) override;
    bool tryPushFrame(engine::AudioFrame frame) override;
    void setEof(engine::StreamEpoch epoch) override;
    void markEof(engine::StreamEpoch epoch) override;
    bool isEofDrained(engine::StreamEpoch epoch) const override;
    void abort() override;
    bool requiresLegacyAudioDispatch() const noexcept override;
    void setDrainCallback(DrainCallback callback) override;

    uint64_t playedBytes() const
    {
        return m_playedBytes.load();
    }

private:
    enum class Lifecycle
    {
        Closed,
        Opening,
        Open,
        Closing
    };

    static void SDLCALL callback(void* userdata, Uint8* stream, int len);
    void fill(Uint8* stream, int len);
    static constexpr std::size_t kAudioSlotCount{16};
    using Slots = std::array<engine::AudioFrame, kAudioSlotCount>;
    void closeDeviceLocked(std::unique_lock<std::mutex>& deviceLock, Slots& retired);

    // Serialize SDL device operations without holding the callback's queue lock.
    std::mutex m_deviceMutex{};
    std::condition_variable m_transition{};
    Lifecycle m_lifecycle{Lifecycle::Closed};
    SDL_AudioDeviceID m_device{0};
    bool m_audioInitialized{false};
    struct Notifications;
    const std::shared_ptr<Notifications> m_events;
    std::thread m_notifier{};
    engine::AudioSpec m_spec{};
    Slots m_slots{};
    std::size_t m_head{0};
    std::size_t m_count{0};
    std::size_t m_offset{0};

    // 已经离开应用层队列（m_slots）、但估算尚未从声卡/扬声器真正播完的音频回调周期数
    // 拆开看就是 pending（尚未完成的）+ periods（音频回调周期数）
    // 单位（1 个 period）：一次 SDL 音频回调的时间长度
    // 取值只有 0 / 1 / 2：
    //    2：有 2 个周期待播完（上一周期正在声卡播 + 本次刚拷入缓冲）；
    //    1：只剩 1 个周期待播完（上一周期已播完，本次这块正在声卡播）；
    //    0：估算管线里已经没有残留的有效音频，只剩下静音。
    int m_pendingPeriods{0};
    bool m_aborted{true};
    bool m_eof{false};
    std::atomic<uint64_t> m_playedBytes{0};
    std::atomic<float> m_volume{1.0F};
    std::atomic<bool> m_muted{false};
};
} // namespace mymedia::audio_sdl

#endif // MYMEDIA_AUDIO_SDL_SDL_AUDIO_OUTPUT_H
