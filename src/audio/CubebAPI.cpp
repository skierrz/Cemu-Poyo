#include "CubebAPI.h"

#include <algorithm>
#include <chrono>

#if BOOST_OS_WINDOWS
#include "audio/ScopedComInit.h"
#include <combaseapi.h>
#include <mmreg.h>
#include <mmsystem.h>
#pragma comment(lib, "Avrt.lib")
#pragma comment(lib, "ksuser.lib")
#endif

namespace
{
static_assert(CubebLifecycleConstants::kOk == CUBEB_OK);
static_assert(CubebLifecycleConstants::kError == CUBEB_ERROR);
static_assert(CubebLifecycleConstants::kErrorInvalidFormat == CUBEB_ERROR_INVALID_FORMAT);
static_assert(CubebLifecycleConstants::kErrorInvalidParameter == CUBEB_ERROR_INVALID_PARAMETER);
static_assert(CubebLifecycleConstants::kErrorNotSupported == CUBEB_ERROR_NOT_SUPPORTED);
static_assert(CubebLifecycleConstants::kErrorDeviceUnavailable == CUBEB_ERROR_DEVICE_UNAVAILABLE);
static_assert(CubebLifecycleConstants::kStateStarted == static_cast<int>(CUBEB_STATE_STARTED));
static_assert(CubebLifecycleConstants::kStateStopped == static_cast<int>(CUBEB_STATE_STOPPED));
static_assert(CubebLifecycleConstants::kStateDrained == static_cast<int>(CUBEB_STATE_DRAINED));
static_assert(CubebLifecycleConstants::kStateError == static_cast<int>(CUBEB_STATE_ERROR));

cubeb_stream_params BuildCubebOutputParams(uint32 samplerate, uint32 channels)
{
	cubeb_stream_params output_params{};
	output_params.format = CUBEB_SAMPLE_S16LE;
	output_params.rate = samplerate;
	output_params.channels = channels;
	output_params.prefs = CUBEB_STREAM_PREF_NONE;

	switch (channels)
	{
	case 8:
		output_params.layout = CUBEB_LAYOUT_3F4_LFE;
		break;
	case 6:
		output_params.layout = CUBEB_LAYOUT_3F2_LFE_BACK;
		break;
	case 4:
		output_params.layout = CUBEB_LAYOUT_QUAD;
		break;
	case 2:
		output_params.layout = CUBEB_LAYOUT_STEREO;
		break;
	default:
		output_params.layout = CUBEB_LAYOUT_MONO;
		break;
	}
	return output_params;
}

int64_t NowMonotonicMs() noexcept
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

int CubebAPI::StreamOps::InitStream(DeviceId devid, StreamHandle* outStream)
{
	if (!s_context || !outStream)
		return CUBEB_ERROR;

#if BOOST_OS_WINDOWS
	ScopedComInit comGuard(COINIT_MULTITHREADED);
#endif

	uint32 latency = 0;
	if (cubeb_get_min_latency(s_context, &output_params, &latency) != CUBEB_OK || latency == 0)
		latency = std::max<uint32>(1u, output_params.rate / 100u);
	latency = std::clamp<uint32>(latency, 1u, 96000u);

	*outStream = nullptr;
	return cubeb_stream_init(s_context, outStream, "Cemu Cubeb output",
	                         nullptr, nullptr,
	                         devid, &output_params,
	                         latency, CubebAPI::data_cb, CubebAPI::state_cb, owner);
}

int CubebAPI::StreamOps::StartStream(StreamHandle stream)
{
#if BOOST_OS_WINDOWS
	ScopedComInit comGuard(COINIT_MULTITHREADED);
#endif
	return cubeb_stream_start(stream);
}

int CubebAPI::StreamOps::StopStream(StreamHandle stream)
{
#if BOOST_OS_WINDOWS
	ScopedComInit comGuard(COINIT_MULTITHREADED);
#endif
	return cubeb_stream_stop(stream);
}

void CubebAPI::StreamOps::DestroyStream(StreamHandle stream)
{
#if BOOST_OS_WINDOWS
	ScopedComInit comGuard(COINIT_MULTITHREADED);
#endif
	cubeb_stream_destroy(stream);
}

int CubebAPI::StreamOps::SetStreamVolume(StreamHandle stream, float volume)
{
#if BOOST_OS_WINDOWS
	ScopedComInit comGuard(COINIT_MULTITHREADED);
#endif
	return cubeb_stream_set_volume(stream, volume);
}

void CubebAPI::StreamOps::OnLog(const char* message)
{
	if (message)
		cemuLog_log(LogType::Force, "{}", message);
}

void CubebAPI::state_cb(cubeb_stream* stream, void* user, cubeb_state state)
{
	if (!stream || !user)
		return;

	auto* thisptr = static_cast<CubebAPI*>(user);
	const bool firstFault = thisptr->m_lifecycle.OnStateCallback(stream, static_cast<int>(state));
	switch (state)
	{
	case CUBEB_STATE_STARTED:
	case CUBEB_STATE_STOPPED:
		break;
	case CUBEB_STATE_DRAINED:
		if (firstFault)
			cemuLog_log(LogType::Force, "Cubeb: audio stream drained; will recreate stream on next Play()");
		break;
	case CUBEB_STATE_ERROR:
		if (firstFault)
			cemuLog_log(LogType::Force, "Cubeb: audio stream entered error state; will recreate stream on next Play()");
		break;
	default:
		break;
	}
}

long CubebAPI::data_cb(cubeb_stream* stream, void* user, const void* inputbuffer, void* outputbuffer, long nframes)
{
	if (!user || !outputbuffer || nframes <= 0)
		return nframes;

	auto* thisptr = static_cast<CubebAPI*>(user);
	const uint32 delayBlocks = thisptr->GetAudioDelay();

	std::lock_guard<std::mutex> lock(thisptr->m_mutex);
	thisptr->m_ring.Pull(outputbuffer, static_cast<size_t>(nframes), delayBlocks);
	return nframes;
}

CubebAPI::CubebAPI(cubeb_devid devid, uint32 samplerate, uint32 channels, uint32 samples_per_block,
                   uint32 bits_per_sample)
	: IAudioAPI(samplerate, channels, samples_per_block, bits_per_sample)
	, m_ring(samplerate, channels, samples_per_block, bits_per_sample, kBlockCount)
	, m_lifecycle(StreamOps{this, BuildCubebOutputParams(samplerate, channels)}, devid)
{
	if (!s_context)
		throw std::runtime_error("can't initialize cubeb device");

	const auto outcome = m_lifecycle.InitInitial(NowMonotonicMs());
	if (outcome == CubebStreamLifecycle<StreamOps>::InitOutcome::FatalInvalidParam)
		throw std::runtime_error("can't initialize cubeb device");
}

CubebAPI::~CubebAPI()
{
	m_lifecycle.Shutdown();
}

bool CubebAPI::NeedAdditionalBlocks() const
{
	return m_ring.NeedAdditionalBlocks(GetAudioDelay());
}

bool CubebAPI::FeedBlock(sint16* data)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_ring.PushBlock(data, GetAudioDelay());
}

bool CubebAPI::Play()
{
	return m_lifecycle.Play(
		NowMonotonicMs(),
		[this]() {
			std::lock_guard<std::mutex> lock(m_mutex);
			m_ring.Clear();
		},
		[this]() {
			std::lock_guard<std::mutex> lock(m_mutex);
			m_ring.TrimToTarget(GetAudioDelay());
		});
}

bool CubebAPI::Stop()
{
	return m_lifecycle.Stop([this]() {
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.Clear();
	});
}

void CubebAPI::NotifyDiscontinuity(uint32 rollbackFrames)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NotifyDiscontinuity(rollbackFrames);
}

void CubebAPI::NotifyRollbackBurst(uint32 rollbackFrames)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NoteRollback(rollbackFrames);
}

void CubebAPI::NotifyTransitionFade()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NotifyTransitionFade();
}

bool CubebAPI::GetRingStats(AudioLatencyRing::Stats& outStats) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	outStats = m_ring.GetStats();
	return true;
}

void CubebAPI::SetVolume(sint32 volume)
{
	IAudioAPI::SetVolume(volume);
	m_lifecycle.SetVolume(static_cast<float>(volume) / 100.0f);
}

bool CubebAPI::InitializeStatic()
{
	if (cubeb_init(&s_context, "Cemu Cubeb", nullptr))
	{
		cemuLog_log(LogType::Force, "can't create cubeb audio api");
		return false;
	}
	return true;
}

void CubebAPI::Destroy()
{
	if (s_context)
	{
		cubeb_destroy(s_context);
		s_context = nullptr;
	}
}

std::vector<IAudioAPI::DeviceDescriptionPtr> CubebAPI::GetDevices()
{
	std::vector<DeviceDescriptionPtr> result;
	// Add the default device to the list
	auto defaultDevice = std::make_shared<CubebDeviceDescription>(nullptr, "default", L"Default Device");
	result.emplace_back(defaultDevice);

	if (!s_context)
		return result;

	cubeb_device_collection devices;
	if (cubeb_enumerate_devices(s_context, CUBEB_DEVICE_TYPE_OUTPUT, &devices) != CUBEB_OK)
		return result;

	result.reserve(devices.count + 1); // The default device already occupies one element

	for (size_t i = 0; i < devices.count; ++i)
	{
		if (devices.device[i].state == CUBEB_DEVICE_STATE_ENABLED)
		{
			auto device = std::make_shared<CubebDeviceDescription>(devices.device[i].devid, devices.device[i].device_id,
																   boost::nowide::widen(
																	   devices.device[i].friendly_name));
			result.emplace_back(device);
		}
	}

	cubeb_device_collection_destroy(s_context, &devices);

	return result;
}
