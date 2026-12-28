#ifndef MYMEDIA_ENGINE_MEDIA_PACKET_H
#define MYMEDIA_ENGINE_MEDIA_PACKET_H

#include <mymedia/engine/engine_exports.h>
#include <mymedia/engine/media_types.h>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mymedia::engine
{
struct MYMEDIA_ENGINE_API MediaPacket
{
    std::shared_ptr<const void> owner{};
    const uint8_t* data{nullptr};
    std::size_t size{0};
    MediaType mediaType{MediaType::Unknown};
    StreamEpoch streamEpoch{kInitialEpoch};
    uint64_t configEpoch{0};
    double ptsSec{kInvalidPts};
    double dtsSec{kInvalidPts};
    double durationSec{0.0};
    std::size_t byteCharge{0};
    bool isKeyFrame{false};
    bool isDiscardable{false};
};
} // namespace mymedia::engine

#endif // MYMEDIA_ENGINE_MEDIA_PACKET_H
