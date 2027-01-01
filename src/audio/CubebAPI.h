#pragma once

#include "AudioLatencyRing.h"
#include "CubebStreamLifecycle.h"
#include "IAudioAPI.h"

#include <cubeb/cubeb.h>

#include <memory>
#include <mutex>

class CubebAPI : public IAudioAPI
{
public:
	class CubebDeviceDescription : public DeviceDescription
	{
	public:
		CubebDeviceDescription(cubeb_devid devid, std::string device_id, const std::wstring& name)
			: DeviceDescription(name), m_devid(devid), m_device_id(std::move(device_id)) { }

		std::wstring GetIdentifier() const override { return boost::nowide::widen(m_device_id); }
		cubeb_devid GetDeviceId() const { return m_devid; }

	private:
		cubeb_devid m_devid;
		std::string m_device_id;
	};

	using CubebDeviceDescriptionPtr = std::shared_ptr<CubebDeviceDescription>;

	CubebAPI(cubeb_devid devid, uint32 samplerate, uint32 channels, uint32 samples_per_block, uint32 bits_per_sample);
	~CubebAPI();

	AudioAPI GetType() const override { return Cubeb; }
	bool NeedAdditionalBlocks() const override;
	bool FeedBlock(sint16* data) override;
	bool Play() override;
	bool Stop() override;
	void NotifyDiscontinuity(uint32 rollbackFrames = 0u) override;
	void NotifyRollbackBurst(uint32 rollbackFrames) override;
	void NotifyTransitionFade() override;
	void SetSlowPaceRate(double rate) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.SetSlowPaceRate(rate);
	}
	void SetOnlineRollbackMode(bool active) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.SetOnlineRollbackMode(active);
	}
	bool GetRingStats(AudioLatencyRing::Stats& outStats) const override;
	void SetVolume(sint32 volume) override;

	static std::vector<DeviceDescriptionPtr> GetDevices();

	static bool InitializeStatic();
	static void Destroy();

private:
	struct StreamOps
	{
		using StreamHandle = cubeb_stream*;
		using DeviceId = cubeb_devid;

		CubebAPI* owner = nullptr;
		cubeb_stream_params output_params{};

		int InitStream(DeviceId devid, StreamHandle* outStream);
		int StartStream(StreamHandle stream);
		int StopStream(StreamHandle stream);
		void DestroyStream(StreamHandle stream);
		int SetStreamVolume(StreamHandle stream, float volume);
		void OnLog(const char* message);
	};

	inline static cubeb* s_context = nullptr;

	// Declaration order matters: m_lifecycle is destroyed first so the cubeb
	// render thread is stopped and joined before m_ring and m_mutex tear down.
	mutable std::mutex m_mutex;
	AudioLatencyRing m_ring;
	CubebStreamLifecycle<StreamOps> m_lifecycle;

	static long data_cb(cubeb_stream* stream, void* user, const void* inputbuffer, void* outputbuffer, long nframes);
	static void state_cb(cubeb_stream* stream, void* user, cubeb_state state);
};
