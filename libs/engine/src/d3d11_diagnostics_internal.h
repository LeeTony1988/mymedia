#ifndef MYMEDIA_ENGINE_D3D11_DIAGNOSTICS_INTERNAL_H
#define MYMEDIA_ENGINE_D3D11_DIAGNOSTICS_INTERNAL_H
#if defined(_WIN32)
#include <array>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3d11.h>
#include <d3d11sdklayers.h>
namespace mymedia::engine::d3d11
{
inline constexpr std::size_t kDiagnosticStackBufferBytes{4096U};
inline bool isD3D11DebugEnabled() noexcept
{
    const char* value{std::getenv("MYMEDIA_D3D11_DEBUG")};
    return value != nullptr && std::strcmp(value, "1") == 0;
}
inline const char* messageCategoryName(D3D11_MESSAGE_CATEGORY category) noexcept
{
    switch (category)
    {
    case D3D11_MESSAGE_CATEGORY_APPLICATION_DEFINED: return "APPLICATION_DEFINED";
    case D3D11_MESSAGE_CATEGORY_MISCELLANEOUS: return "MISCELLANEOUS";
    case D3D11_MESSAGE_CATEGORY_INITIALIZATION: return "INITIALIZATION";
    case D3D11_MESSAGE_CATEGORY_CLEANUP: return "CLEANUP";
    case D3D11_MESSAGE_CATEGORY_COMPILATION: return "COMPILATION";
    case D3D11_MESSAGE_CATEGORY_STATE_CREATION: return "STATE_CREATION";
    case D3D11_MESSAGE_CATEGORY_STATE_SETTING: return "STATE_SETTING";
    case D3D11_MESSAGE_CATEGORY_STATE_GETTING: return "STATE_GETTING";
    case D3D11_MESSAGE_CATEGORY_RESOURCE_MANIPULATION: return "RESOURCE_MANIPULATION";
    case D3D11_MESSAGE_CATEGORY_EXECUTION: return "EXECUTION";
    case D3D11_MESSAGE_CATEGORY_SHADER: return "SHADER";
    default: return "UNKNOWN";
    }
}
inline const char* messageSeverityName(D3D11_MESSAGE_SEVERITY severity) noexcept
{
    switch (severity)
    {
    case D3D11_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
    case D3D11_MESSAGE_SEVERITY_ERROR: return "ERROR";
    case D3D11_MESSAGE_SEVERITY_WARNING: return "WARNING";
    case D3D11_MESSAGE_SEVERITY_INFO: return "INFO";
    case D3D11_MESSAGE_SEVERITY_MESSAGE: return "MESSAGE";
    default: return "UNKNOWN";
    }
}
inline UINT64 dumpDiagnostics(ID3D11InfoQueue* queue, const char* point,
                              std::atomic<uint64_t>* counter = nullptr) noexcept
{
    if (!queue)
        return 0U;
    const UINT64 count{queue->GetNumStoredMessages()};
    if (count == 0U)
        return 0U;
    UINT64 issues{};
    std::fprintf(stderr, "[D3D11_DEBUG] point=%s messages=%llu\n", point ? point : "unknown",
        static_cast<unsigned long long>(count));
    alignas(D3D11_MESSAGE) std::array<char, kDiagnosticStackBufferBytes> storage{};
    for (UINT64 index{}; index < count; ++index)
    {
        SIZE_T size{};
        if (FAILED(queue->GetMessage(index, nullptr, &size)) || size == 0U)
            continue;
        if (size > storage.size())
        {
            ++issues;
            std::fprintf(stderr, "[D3D11_DEBUG] Message index=%llu exceeds diagnostic buffer (%zu bytes)\n",
                static_cast<unsigned long long>(index), static_cast<std::size_t>(size));
            continue;
        }
        D3D11_MESSAGE* message{reinterpret_cast<D3D11_MESSAGE*>(storage.data())};
        if (FAILED(queue->GetMessage(index, message, &size))
            || (message->Severity != D3D11_MESSAGE_SEVERITY_CORRUPTION
                && message->Severity != D3D11_MESSAGE_SEVERITY_ERROR
                && message->Severity != D3D11_MESSAGE_SEVERITY_WARNING))
            continue;
        ++issues;
        const UINT descriptionLength{static_cast<UINT>(message->DescriptionByteLength)};
        std::fprintf(stderr, "[D3D11_DEBUG] Message ID=%d Category=%s Severity=%s Description=%.*s\n",
            message->ID, messageCategoryName(message->Category), messageSeverityName(message->Severity),
            static_cast<int>(descriptionLength), message->pDescription ? message->pDescription : "");
    }
    queue->ClearStoredMessages();
    if (counter)
        counter->fetch_add(issues, std::memory_order_relaxed);
    return issues;
}
}
#endif
#endif // MYMEDIA_ENGINE_D3D11_DIAGNOSTICS_INTERNAL_H