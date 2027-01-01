#include "ClipRenderAudioAPI.h"

std::atomic<ClipRenderAudioAPI::AudioTapFn> ClipRenderAudioAPI::s_tapFn{ nullptr };
std::atomic<ClipRenderAudioAPI::HasRoomFn> ClipRenderAudioAPI::s_hasRoomFn{ nullptr };

ClipRenderAudioAPI::ClipRenderAudioAPI(bool isTv, sint32 samplerate, sint32 channels, sint32 samples_per_block, sint32 bits_per_sample)
	: IAudioAPI(samplerate, channels, samples_per_block, bits_per_sample)
	, m_isTv(isTv)
{
}

void ClipRenderAudioAPI::RegisterCallbacks(AudioTapFn tapFn, HasRoomFn hasRoomFn) noexcept
{
	s_tapFn.store(tapFn, std::memory_order_release);
	s_hasRoomFn.store(hasRoomFn, std::memory_order_release);
}

bool ClipRenderAudioAPI::NeedAdditionalBlocks() const
{
	if (!m_isTv)
		return true;
	const auto hasRoom = s_hasRoomFn.load(std::memory_order_acquire);
	return hasRoom ? hasRoom() : true;
}

bool ClipRenderAudioAPI::FeedBlock(sint16* data)
{
	if (!m_isTv || !data)
		return true;
	if (const auto tap = s_tapFn.load(std::memory_order_acquire))
		tap(data, m_samplesPerBlock, m_channels);
	return true;
}

bool ClipRenderAudioAPI::Play()
{
	m_playing = true;
	return true;
}

bool ClipRenderAudioAPI::Stop()
{
	m_playing = false;
	return true;
}
