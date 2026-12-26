#include <mymedia/engine/player.h>
#include <memory>
#include "player_control.h"
#include "player_pipeline.h"

namespace mymedia::engine
{
using base::Status;

struct Player::Impl
{
    PlayerControl m_control{};
    PlayerPipeline m_pipeline{m_control};
};

Player::Player()
    : m_impl{std::make_unique<Impl>()}
{
}

Player::~Player()
{
    stop();
}

Status Player::open(const std::string& url, IVideoSink* videoSink, IAudioOutput* audioOutput, IPlayerObserver* observer)
{
    return m_impl->m_pipeline.open(url, videoSink, audioOutput, observer);
}

Status Player::start()
{
    return m_impl->m_pipeline.start();
}

Status Player::pause()
{
    return m_impl->m_pipeline.setPaused(true);
}

Status Player::resume()
{
    return m_impl->m_pipeline.setPaused(false);
}

Status Player::seek(double targetSec, SeekMode mode)
{
    return m_impl->m_pipeline.seek(targetSec, mode);
}

void Player::stop()
{
    m_impl->m_pipeline.stop();
}

PlayerState Player::state() const
{
    return m_impl->m_control.state();
}

bool Player::isFinished() const
{
    return m_impl->m_control.isFinished();
}

MediaInfo Player::mediaInfo() const
{
    return m_impl->m_control.mediaInfo();
}

PlayerStats Player::stats() const
{
    return m_impl->m_pipeline.stats();
}

Status Player::status() const
{
    return m_impl->m_control.status();
}
} // namespace mymedia::engine
