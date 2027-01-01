

//#if (_WIN32_WINNT >= 0x0602 /*_WIN32_WINNT_WIN8*/)

#include <wrl/client.h>
#include <xaudio2.h>

#ifndef XAUDIO2_DLL
#error wrong <xaudio2.h> included!
#endif

#include "XAudio2API.h"
#include "audio/ScopedComInit.h"
#include "util/helpers/helpers.h"

#include <WbemCli.h>
#include <OleAuto.h>
#include <system_error>

// guid from mmdeviceapi.h
static const GUID DEVINTERFACE_AUDIO_RENDER_GUID = { 0xe6327cad, 0xdcec, 0x4949, 0xae, 0x8a, 0x99, 0x1e, 0x97, 0x6a, 0x79, 0xd2 };

#pragma comment(lib, "wbemuuid.lib")

static_assert(IAudioAPI::kBlockCount < XAUDIO2_MAX_QUEUED_BUFFERS, "too many xaudio2 buffers");

HMODULE XAudio2API::s_xaudio_dll = nullptr;
std::vector<XAudio2API::DeviceDescriptionPtr> XAudio2API::s_devices;

struct XAudio2API::VoiceCallback final : public IXAudio2VoiceCallback
{
	XAudio2API* owner = nullptr;
	explicit VoiceCallback(XAudio2API* o) : owner(o) {}

	void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
	void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
	void STDMETHODCALLTYPE OnStreamEnd() override {}
	void STDMETHODCALLTYPE OnBufferStart(void*) override {}
	void STDMETHODCALLTYPE OnBufferEnd(void*) override
	{
		if (owner)
			owner->OnVoiceBufferEnd();
	}
	void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
	void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT) override {}
};

XAudio2API::XAudio2API(std::wstring device_id, uint32 samplerate, uint32 channels, uint32 samples_per_block, uint32 bits_per_sample)
	: IAudioAPI(samplerate, channels, samples_per_block, bits_per_sample)
	, m_device_id(std::move(device_id))
	, m_voice_callback(std::make_unique<VoiceCallback>(this))
	, m_ring(samplerate, channels, samples_per_block, bits_per_sample, kBlockCount)
{
	const auto _XAudio2Create = (decltype(&XAudio2Create))GetProcAddress(s_xaudio_dll, "XAudio2Create");
	if (!_XAudio2Create)
		throw std::runtime_error("can't find XAudio2Create import");

	HRESULT hres;
	if (FAILED((hres = _XAudio2Create(&m_xaudio, 0, XAUDIO2_DEFAULT_PROCESSOR))))
		throw std::runtime_error(fmt::format("can't create xaudio device (hres: {:#x})", hres));


	IXAudio2MasteringVoice* mastering_voice;
	if (FAILED((hres = m_xaudio->CreateMasteringVoice(&mastering_voice, channels, samplerate, 0, m_device_id.empty() ? nullptr : m_device_id.c_str()))))
		throw std::runtime_error(fmt::format("can't create xaudio mastering voice (hres: {:#x})", hres));

	m_mastering_voice.reset(mastering_voice);

	m_wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
	m_wfx.Format.nChannels = channels;
	m_wfx.Format.nSamplesPerSec = samplerate;
	m_wfx.Format.wBitsPerSample = bits_per_sample;
	m_wfx.Format.nBlockAlign = (m_wfx.Format.nChannels * m_wfx.Format.wBitsPerSample) / 8; // must equal (nChannels × wBitsPerSample) / 8
	m_wfx.Format.nAvgBytesPerSec = m_wfx.Format.nSamplesPerSec * m_wfx.Format.nBlockAlign; // must equal nSamplesPerSec × nBlockAlign.
	m_wfx.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);

	m_wfx.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
	m_wfx.Samples.wValidBitsPerSample = bits_per_sample;
	switch(channels)
	{
	case 8:
		m_wfx.dwChannelMask |= (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT | SPEAKER_FRONT_LEFT_OF_CENTER | SPEAKER_FRONT_RIGHT_OF_CENTER);
		break;
	case 6:
		m_wfx.dwChannelMask |= (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT);
		break;
	case 4:
		m_wfx.dwChannelMask |= (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT);
		break;
	case 2:
		m_wfx.dwChannelMask |= (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
		break;
	default:
		m_wfx.dwChannelMask = 0;
		break;
	}
	
	IXAudio2SourceVoice* source_voice;
	if (FAILED((hres = m_xaudio->CreateSourceVoice(&source_voice, &m_wfx.Format, 0, 1.0f, m_voice_callback.get()))))
		throw std::runtime_error(fmt::format("can't create xaudio source voice (hres: {:#x})", hres));

	m_source_voice = decltype(m_source_voice)(source_voice);

	m_sound_buffer_size = kBlockCount * (samples_per_block * channels * (bits_per_sample / 8));

	for (uint32 i = 0; i < kBlockCount; ++i)
		m_audio_buffer[i] = std::make_unique<uint8[]>(m_bytesPerBlock);

	m_xaudio->StartEngine();
}

void XAudio2API::VoiceDeleter::operator()(IXAudio2Voice* ptr) const
{
	if (ptr)
		ptr->DestroyVoice();
}

XAudio2API::~XAudio2API()
{
	m_accept_callbacks.store(false, std::memory_order_release);
	if(m_xaudio)
		m_xaudio->StopEngine();

	XAudio2API::Stop();
	m_source_voice.reset();
	m_mastering_voice.reset();
}

void XAudio2API::SetVolume(sint32 volume)
{
	IAudioAPI::SetVolume(volume);
	m_mastering_voice->SetVolume((float)volume / 100.0f);
}

bool XAudio2API::Play()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_playing)
		return true;

	m_ring.TrimToTarget(GetAudioDelay());
	m_accept_callbacks.store(true, std::memory_order_release);
	m_playing = SUCCEEDED(m_source_voice->Start());
	if (m_playing)
		SubmitPendingLocked(false);
	else
		m_accept_callbacks.store(false, std::memory_order_release);
	return m_playing;
}

bool XAudio2API::Stop()
{
	m_accept_callbacks.store(false, std::memory_order_release);
	bool wasPlaying = false;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		wasPlaying = m_playing;
		m_playing = false;
		m_ring.Clear();
		m_blocks_queued = 0;
	}
	if (!wasPlaying)
		return true;

	const bool stopped = SUCCEEDED(m_source_voice->Stop());
	m_source_voice->FlushSourceBuffers();
	return stopped;
}

bool XAudio2API::InitializeStatic()
{
	if (s_xaudio_dll)
		return true;

	// win 10
	s_xaudio_dll = LoadLibraryEx(XAUDIO2_DLL, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

	try
	{
		if (!s_xaudio_dll)
			throw std::exception();

		const auto _XAudio2Create = (decltype(&XAudio2Create))GetProcAddress(s_xaudio_dll, "XAudio2Create");
		if (!_XAudio2Create)
			throw std::exception();

		RefreshDevices();
		return true;
	}
	catch (const std::exception&)
	{
		if (s_xaudio_dll)
			FreeLibrary(s_xaudio_dll);

		return false;
	}
}

void XAudio2API::Destroy()
{
	if (s_xaudio_dll)
		FreeLibrary(s_xaudio_dll);
}

const std::vector<XAudio2API::DeviceDescriptionPtr>& XAudio2API::RefreshDevices()
{
	s_devices.clear();

	ScopedComInit comGuard(COINIT_MULTITHREADED);
	if (!comGuard.IsComUsable())
	{
		cemuLog_log(LogType::Force, "XAudio2API::RefreshDevices: CoInitializeEx failed (code: 0x{:08x})", static_cast<uint32>(comGuard.Result()));
		return s_devices;
	}

	try
	{
		Microsoft::WRL::ComPtr<IWbemLocator> wbem_locator;

		HRESULT hres = CoCreateInstance(__uuidof(WbemLocator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wbem_locator));
		if (FAILED(hres))
			throw std::system_error(hres, std::system_category());

		std::shared_ptr<OLECHAR> path(SysAllocString(LR"(\\.\root\cimv2)"), SysFreeString);
		std::shared_ptr<OLECHAR> language(SysAllocString(L"WQL"), SysFreeString);
		std::shared_ptr<OLECHAR> query(SysAllocString(LR"(SELECT Name,DeviceID FROM Win32_PNPEntity WHERE PNPClass = "AudioEndpoint")"), SysFreeString);
		std::shared_ptr<OLECHAR> name_row(SysAllocString(L"Name"), SysFreeString);
		std::shared_ptr<OLECHAR> device_id_row(SysAllocString(L"DeviceID"), SysFreeString);

		Microsoft::WRL::ComPtr<IWbemServices> wbem_services;
		hres = wbem_locator->ConnectServer(path.get(), nullptr, nullptr, nullptr, 0, nullptr, nullptr, &wbem_services);

		if (FAILED(hres))
			throw std::system_error(hres, std::system_category());

		hres = CoSetProxyBlanket(wbem_services.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
		if (FAILED(hres))
			throw std::system_error(hres, std::system_category());

		Microsoft::WRL::ComPtr<IEnumWbemClassObject> wbem_enum;
		hres = wbem_services->ExecQuery(language.get(), query.get(), WBEM_FLAG_RETURN_WBEM_COMPLETE | WBEM_FLAG_FORWARD_ONLY, nullptr, &wbem_enum);
		if (FAILED(hres))
			throw std::system_error(hres, std::system_category());

		ULONG returned;
		IWbemClassObject* object[20];
		// WBEM_S_TIMEDOUT
		while (SUCCEEDED(hres = wbem_enum->Next(100, 20, object, &returned)) && returned > 0)
		{
			for (ULONG i = 0; i < returned; ++i)
			{
				std::wstring name, device_id;

				VARIANT var;
				if (SUCCEEDED(object[i]->Get(name_row.get(), 0L, &var, NULL, NULL)) && var.vt == VT_BSTR && var.bstrVal)
				{
					name = var.bstrVal;
					if (SUCCEEDED(object[i]->Get(device_id_row.get(), 0L, &var, NULL, NULL)) && var.vt == VT_BSTR && var.bstrVal)
					{
						std::wstring id = var.bstrVal;

						if(id.find(L"{0.0.0.00000000}") == std::wstring::npos)
						{
							object[i]->Release();
							continue;
						}

						std::replace(id.begin(), id.end(), L'\\', L'#'); // xaudio devices have "#" instead of backslashes
						
						std::wstringstream tmp;
						tmp << L"\\\\?\\" << id << L"#{" << WStringFromGUID(DEVINTERFACE_AUDIO_RENDER_GUID) << L"}";
						device_id = tmp.str();
					}
				}
			
				auto device = std::make_shared<XAudio2DeviceDescription>(name,device_id);
				s_devices.emplace_back(device);

				object[i]->Release();
			}
		}

		// Only add default device if audio devices exist
		if (s_devices.size() > 0) {
			auto default_device = std::make_shared<XAudio2DeviceDescription>(L"Primary Sound Driver", L"");
			s_devices.insert(s_devices.begin(), default_device);
		}
	}
	catch (const std::system_error& ex)
	{
		cemuLog_log(LogType::Force, "XAudio2API::RefreshDevices: error while refreshing device list ({} - code: 0x{:08x})", ex.what(), ex.code().value());
	}

	return s_devices;
}

void XAudio2API::SubmitPendingLocked(bool allowFadeDrain)
{
	if (!m_source_voice || !m_playing)
		return;
	const uint32 delay = GetAudioDelay();
	const uint32 maxQueued = ComputeMaxQueuedBlocks(delay);
	const uint32 targetHwBlocks = std::clamp<uint32>(delay, 1u, std::min<uint32>(3u, maxQueued));
	const auto policy = m_ring.ComputePolicy(delay);
	uint32 queued = GetQueuedBuffers();
	while (queued < targetHwBlocks)
	{
		const size_t buffered = m_ring.BufferedFrames();
		const bool needsFade = allowFadeDrain && m_ring.NeedsFadeOutDrain();
		if (buffered == 0u && !needsFade)
			break;
		if (m_ring.IsRepriming() && !needsFade && buffered < policy.reprimeThresholdFrames)
			break;

		const size_t hwFrames = static_cast<size_t>(queued) * m_samplesPerBlock;
		m_ring.Pull(m_audio_buffer[m_offset].get(), m_samplesPerBlock, delay, hwFrames);
		XAUDIO2_BUFFER buffer{};
		buffer.AudioBytes = m_bytesPerBlock;
		buffer.pAudioData = m_audio_buffer[m_offset].get();
		if (FAILED(m_source_voice->SubmitSourceBuffer(&buffer)))
			break;
		m_offset = (m_offset + 1u) % kBlockCount;
		++queued;
	}
	m_blocks_queued = queued;
}

void XAudio2API::OnVoiceBufferEnd()
{
	if (!m_accept_callbacks.load(std::memory_order_acquire))
		return;
	std::lock_guard<std::mutex> lock(m_mutex);
	if (!m_accept_callbacks.load(std::memory_order_acquire))
		return;
	SubmitPendingLocked(true);
}

bool XAudio2API::FeedBlock(sint16* data)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const bool ok = m_ring.PushBlock(data, GetAudioDelay());
	if (m_playing)
		SubmitPendingLocked(false);
	return ok;
}

void XAudio2API::NotifyDiscontinuity(uint32 rollbackFrames)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NotifyDiscontinuity(rollbackFrames);
}

void XAudio2API::NotifyRollbackBurst(uint32 rollbackFrames)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NoteRollback(rollbackFrames);
}

void XAudio2API::NotifyTransitionFade()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NotifyTransitionFade();
	if (m_playing)
		SubmitPendingLocked(true);
}

bool XAudio2API::GetRingStats(AudioLatencyRing::Stats& outStats) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	outStats = m_ring.GetStats();
	return true;
}

uint32 XAudio2API::GetQueuedBuffers() const
{
	XAUDIO2_VOICE_STATE state{};
	m_source_voice->GetState(&state);
	return state.BuffersQueued;
}

bool XAudio2API::NeedAdditionalBlocks() const
{
	const size_t hwFrames = static_cast<size_t>(GetQueuedBuffers()) * m_samplesPerBlock;
	return m_ring.NeedAdditionalBlocksWithExternal(GetAudioDelay(), hwFrames);
}
