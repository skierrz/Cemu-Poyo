#pragma once

#include "IAudioAPI.h"

#include <atomic>

// Silent deterministic audio sink used during headless `--render` clip export.
// Captures native 48 kHz 16-bit signed interleaved TV PCM directly from snd_core
// (0 bytes edited in src/Cafe/OS/libs/snd_core/) with zero host audio device output.
class ClipRenderAudioAPI final : public IAudioAPI
{
public:
	using AudioTapFn = void (*)(const sint16* samples, uint32 frames, uint32 channels);
	using HasRoomFn = bool (*)();

	ClipRenderAudioAPI(bool isTv, sint32 samplerate, sint32 channels, sint32 samples_per_block, sint32 bits_per_sample);
	~ClipRenderAudioAPI() override = default;

	AudioAPI GetType() const override { return Cubeb; }

	bool NeedAdditionalBlocks() const override;
	bool FeedBlock(sint16* data) override;
	bool Play() override;
	bool Stop() override;

	static void RegisterCallbacks(AudioTapFn tapFn, HasRoomFn hasRoomFn) noexcept;

private:
	bool m_isTv = true;
	static std::atomic<AudioTapFn> s_tapFn;
	static std::atomic<HasRoomFn> s_hasRoomFn;
};
