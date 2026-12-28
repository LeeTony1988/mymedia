#ifndef MYMEDIA_PROTOCOL_SPS_PARSER_H
#define MYMEDIA_PROTOCOL_SPS_PARSER_H

#include <mymedia/engine/media_types.h>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mymedia::protocol
{
bool parseH264Sps(const uint8_t* nalu, std::size_t size, int& width, int& height, double& fps);
bool parseHevcSps(const uint8_t* nalu, std::size_t size, int& width, int& height);
void populateVideoInfoFromAvcc(const std::vector<uint8_t>& avcc, engine::VideoStreamInfo& video);
void populateVideoInfoFromHvcc(const std::vector<uint8_t>& hvcc, engine::VideoStreamInfo& video);
void populateVideoInfoFromAnnexB(const std::vector<uint8_t>& annexB, bool isHevc, engine::VideoStreamInfo& video);
} // namespace mymedia::protocol

#endif // MYMEDIA_PROTOCOL_SPS_PARSER_H
