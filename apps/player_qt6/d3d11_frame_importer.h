#ifndef MYMEDIA_PLAYER_QT6_D3D11_FRAME_IMPORTER_H
#define MYMEDIA_PLAYER_QT6_D3D11_FRAME_IMPORTER_H

#include "video_item.h"
#include <chrono>
#include <optional>

class QRhi;
struct ImportedSurface;

struct TextureInfo
{
    void* m_nativeTexture{};
    QSize m_codedSize{};
    uint64_t m_surfaceId{};
    mymedia::engine::NativePixelFormat m_nativeFormat{mymedia::engine::NativePixelFormat::Nv12};

    std::shared_ptr<ImportedSurface> m_owner{};

    bool operator==(const TextureInfo& other) const
    {
        return m_nativeTexture == other.m_nativeTexture && m_codedSize == other.m_codedSize
            && m_surfaceId == other.m_surfaceId && m_nativeFormat == other.m_nativeFormat;
    }
};


class D3D11FrameImporter final
{
public:
    using Slot = std::shared_ptr<VideoItem::SnapshotSlot>;
    using Clock = std::chrono::steady_clock;
    enum class ReadResult { Ready, Retry, Skip, Recover, Failed };
    class ReadGuard final
    {
    public:
        ReadGuard() = default;
        ~ReadGuard();
        bool release() noexcept;
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    private:
        friend class D3D11FrameImporter;
        std::shared_ptr<ImportedSurface> m_held{};
        uint64_t m_key{};
    };

    static Slot makeSlot(const Slot& previous);
    void initialize(QRhi* device);
    void reset();
    void clearSource();
    void swapped();
    int32_t removedReason(QRhi* device) const;
    bool prepare(mymedia::engine::VideoFrame& frame, const Slot& slot, bool paused, TextureInfo& info);
    ReadResult acquire(const mymedia::engine::GpuVideoFrame& gpu, bool paused, ReadGuard& guard);
    ReadResult timeout(bool paused, Clock::time_point now);
    bool failed(const mymedia::engine::GpuVideoFrame& gpu);
    void presented() noexcept;
    void newPublication() noexcept { m_pausedTimeoutRetries = 0U; }
    void copySnapshot();
    void publishSnapshot(const Slot& slot, const mymedia::engine::VideoFrame& frame, const TextureInfo& info);

private:
    QRhi* m_device{};
    std::shared_ptr<ImportedSurface> m_source{};
    std::shared_ptr<ImportedSurface> m_capture{};
    std::vector<std::weak_ptr<ImportedSurface>> m_cache{};
    std::optional<uint64_t> m_adapterLuid{};
    uint32_t m_consecutiveSyncFailures{};
    uint32_t m_pausedTimeoutRetries{};
    std::optional<Clock::time_point> m_timeoutSince{};
    bool m_timeoutRecoveryIssued{};
};

#endif // MYMEDIA_PLAYER_QT6_D3D11_FRAME_IMPORTER_H
