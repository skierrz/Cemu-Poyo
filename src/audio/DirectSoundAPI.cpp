#include "DirectSoundAPI.h"

#include "util/helpers/helpers.h"
#include "WindowSystem.h"
#include <wrl/client.h>

#pragma comment(lib, "Dsound.lib")

std::wstring DirectSoundAPI::DirectSoundDeviceDescription::GetIdentifier() const
{
	return m_guid ? WStringFromGUID(*m_guid) : L"default";
}

DirectSoundAPI::DirectSoundAPI(GUID* guid, sint32 samplerate, sint32 channels, sint32 samples_per_block, sint32 bits_per_sample)
	: IAudioAPI(samplerate, channels, samples_per_block, bits_per_sample)
	, m_ring(samplerate, channels, samples_per_block, bits_per_sample, kBlockCount)
	, m_pull_scratch(m_bytesPerBlock, 0u)
{
	if (DirectSoundCreate8(guid, &m_direct_sound, nullptr) != DS_OK)
		throw std::runtime_error("can't create directsound device");

	if (FAILED(m_direct_sound->SetCooperativeLevel(static_cast<HWND>(WindowSystem::GetWindowInfo().window_main.surface), DSSCL_PRIORITY)))
		throw std::runtime_error("can't set directsound priority");

	DSBUFFERDESC bd{};
	bd.dwSize = sizeof(DSBUFFERDESC);
	bd.dwFlags = DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_CTRLVOLUME | DSBCAPS_GLOBALFOCUS | DSBCAPS_CTRLPOSITIONNOTIFY;
	bd.dwBufferBytes = kBufferCount * m_bytesPerBlock; // kBlockCount * (samples_per_block * channels * (bits_per_sample / 8));
	bd.lpwfxFormat = (LPWAVEFORMATEX)&m_wfx;

	Microsoft::WRL::ComPtr<IDirectSoundBuffer> sound_buffer;
	if (FAILED(m_direct_sound->CreateSoundBuffer(&bd, &sound_buffer, nullptr)))
		throw std::runtime_error("can't create directsound soundbuffer");

	DSBCAPS caps{};
	caps.dwSize = sizeof(DSBCAPS);
	if (FAILED(sound_buffer->GetCaps(&caps)))
		throw std::runtime_error("can't get directsound soundbuffer size");

	m_sound_buffer_size = caps.dwBufferBytes;

	Microsoft::WRL::ComPtr<IDirectSoundNotify8> notify8;

	if (FAILED(sound_buffer->QueryInterface(IID_IDirectSoundBuffer8, &m_sound_buffer)))
	{
		throw std::runtime_error("can't get directsound buffer interface");
	}

	if (FAILED(sound_buffer->QueryInterface(IID_IDirectSoundNotify8, &m_notify)))
	{
		throw std::runtime_error("can't get directsound notify interface");
	}

	{ // initialize sound buffer
		void *ptr1, *ptr2;
		DWORD bytes1, bytes2;
		m_sound_buffer->Lock(0, m_sound_buffer_size, &ptr1, &bytes1, &ptr2, &bytes2, 0);
		memset(ptr1, 0x00, bytes1);
		if (ptr2 && bytes2 > 0)
			memset(ptr2, 0x00, bytes2);
		m_sound_buffer->Unlock(ptr1, bytes1, ptr2, bytes2);
	}

	m_sound_buffer->SetCurrentPosition(0);

	DSBPOSITIONNOTIFY notify[kBufferCount]{};
	for (size_t i = 0; i < kBufferCount; ++i)
	{
		m_notify_event[i] = CreateEvent(nullptr, FALSE, FALSE, nullptr);

		notify[i].hEventNotify = m_notify_event[i];
		//notify[i].dwOffset = ((i*2) + 1) * (m_bytes_per_block / 2);
		notify[i].dwOffset = (i * m_bytesPerBlock);
	}

	if (FAILED(m_notify->SetNotificationPositions(kBufferCount, notify)))
		throw std::runtime_error("can't set directsound notify positions");

	m_running = true;
	m_thread = std::thread(&DirectSoundAPI::AudioThread, this);
#if BOOST_OS_WINDOWS
	SetThreadPriority(m_thread.native_handle(), THREAD_PRIORITY_TIME_CRITICAL);
#endif
}

void DirectSoundAPI::AudioThread()
{
	while (m_running)
	{
		HRESULT hr = WaitForMultipleObjects(m_notify_event.size(), m_notify_event.data(), FALSE, 10);
		if (WAIT_OBJECT_0 <= hr && hr <= WAIT_OBJECT_0 + kBufferCount)
		{
			// write to the following buffer
			const sint32 position = (hr - WAIT_OBJECT_0 + 1) % kBufferCount;

			void *ptr1, *ptr2;
			DWORD bytes1, bytes2;
			hr = m_sound_buffer->Lock(position * m_bytesPerBlock, m_bytesPerBlock, &ptr1, &bytes1, &ptr2, &bytes2, 0);
			if (hr == DSERR_BUFFERLOST)
			{
				m_sound_buffer->Restore();
				hr = m_sound_buffer->Lock(position * m_bytesPerBlock, m_bytesPerBlock, &ptr1, &bytes1, &ptr2, &bytes2, 0);
			}

			if (FAILED(hr))
			{
				cemuLog_log(LogType::Force, "DirectSound: Dropped audio block due to locking failure");
				continue;
			}

			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_ring.Pull(m_pull_scratch.data(), m_samplesPerBlock, GetAudioDelay());
				const DWORD copy1 = std::min<DWORD>(bytes1, static_cast<DWORD>(m_pull_scratch.size()));
				if (ptr1 && copy1 > 0)
					memcpy(ptr1, m_pull_scratch.data(), copy1);
				if (ptr2 && bytes2 > 0 && copy1 < m_pull_scratch.size())
				{
					const DWORD copy2 = std::min<DWORD>(bytes2, static_cast<DWORD>(m_pull_scratch.size()) - copy1);
					memcpy(ptr2, m_pull_scratch.data() + copy1, copy2);
				}
			}

			m_sound_buffer->Unlock(ptr1, bytes1, ptr2, bytes2);
		}
	}
}

DirectSoundAPI::~DirectSoundAPI()
{
	m_running = false;
	DirectSoundAPI::Stop();
	
	if(m_thread.joinable())
		m_thread.join();

	for(auto entry : m_notify_event)
	{
		if (entry)
			CloseHandle(entry);
	}
}

bool DirectSoundAPI::Play()
{
	if (m_playing)
		return true;

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.TrimToTarget(GetAudioDelay());
	}
	m_playing = SUCCEEDED(m_sound_buffer->Play(0, 0, DSBPLAY_LOOPING));
	return m_playing;
}

bool DirectSoundAPI::Stop()
{
	bool ok = true;
	if (m_playing)
	{
		m_playing = FAILED(m_sound_buffer->Stop());
		ok = !m_playing;
	}
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.Clear();
	}
	return ok;
}

bool DirectSoundAPI::FeedBlock(sint16* data)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const uint32 delay = GetAudioDelay();
	const uint32 boundedDelay = std::min<uint32>(delay, ComputeMaxQueuedBlocks(delay));
	return m_ring.PushBlock(data, boundedDelay);
}

void DirectSoundAPI::NotifyDiscontinuity(uint32 rollbackFrames)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NotifyDiscontinuity(rollbackFrames);
}

void DirectSoundAPI::NotifyRollbackBurst(uint32 rollbackFrames)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NoteRollback(rollbackFrames);
}

void DirectSoundAPI::NotifyTransitionFade()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NotifyTransitionFade();
}

bool DirectSoundAPI::GetRingStats(AudioLatencyRing::Stats& outStats) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	outStats = m_ring.GetStats();
	return true;
}

void DirectSoundAPI::SetVolume(sint32 volume)
{
	IAudioAPI::SetVolume(volume);

	const LONG value = pow((float)volume / 100.0f, 0.20f) * (DSBVOLUME_MAX - DSBVOLUME_MIN) + DSBVOLUME_MIN;
	m_sound_buffer->SetVolume(value);
}

bool DirectSoundAPI::NeedAdditionalBlocks() const
{
	return m_ring.NeedAdditionalBlocks(GetAudioDelay());
}

std::vector<DirectSoundAPI::DeviceDescriptionPtr> DirectSoundAPI::GetDevices()
{
	std::vector<DeviceDescriptionPtr> result;

	DirectSoundEnumerateW(
		[](LPGUID lpGuid, LPCWSTR lpcstrDescription, LPCWSTR lpcstrModule, LPVOID lpContext) -> BOOL
		{
			auto results = (std::vector<DeviceDescriptionPtr>*)lpContext;
			auto obj = std::make_shared<DirectSoundDeviceDescription>(lpcstrDescription, lpGuid);
			results->emplace_back(obj);
			return TRUE;
		}, &result);

	//Exclude default primary sound device if no other sound devices are available
	if (result.size() == 1 && result.at(0).get()->GetIdentifier() == L"default") {
		result.clear();
	}
	
	return result;
}

std::vector<DirectSoundAPI::DeviceDescriptionPtr> DirectSoundAPI::GetInputDevices()
{
	std::vector<DeviceDescriptionPtr> result;

	DirectSoundCaptureEnumerateW(
		[](LPGUID lpGuid, LPCWSTR lpcstrDescription, LPCWSTR lpcstrModule, LPVOID lpContext) -> BOOL
	{
		auto results = (std::vector<DirectSoundDeviceDescriptionPtr>*)lpContext;
		auto obj = std::make_shared<DirectSoundDeviceDescription>(lpcstrDescription, lpGuid);
		results->emplace_back(obj);
		return TRUE;
	}, &result);

	return result;
}
