#pragma once

// Game-agnostic Online/Gameplay-Rollback Plugin interface.
// Keeps core Cemu subsystems (VPAD, KPAD, GameCubeAdapter, IOSU ACT/FPD,
// coreinit Time, LatteOverlay, Rollback, RollbackNet, RollbackHarness)
// completely decoupled from any game-specific online plugin (e.g. Smash 4).

#include "input/api/GameCube/GCPadStatus.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace picojson
{
	class value;
	using object = std::map<std::string, value>;
}

namespace Rollback
{
	struct PadInput;
}

namespace OnlinePlugin
{
	enum class LocalPadSource : uint8_t
	{
		Vpad = 0,
		Kpad = 1,
		GameCube = 2,
	};

	enum class HarnessResult : uint8_t
	{
		Unhandled = 0,
		Ok = 1,
		Error = 2,
	};

	enum OutputShaderStageFlags : uint32_t
	{
		kOutputStageFlagLiveBattle = 1u << 0,
		kOutputStageFlagFinalDestination = 1u << 1,
		kOutputStageFlagContextValid = 1u << 2,
	};

	class IPlugin
	{
	public:
		virtual ~IPlugin() = default;

		// Lifecycle
		virtual void OnTitleLoaded() = 0;
		virtual void OnFrameBoundary(int32_t& coreIndex) = 0;
		virtual void PrepareShutdownBeforeTitleStop() {}
		virtual void Shutdown() = 0;

		// Gameplay-only rollback state
		virtual bool IsGameplayRollbackEnabled() const = 0;
		virtual bool IsGameplayRollbackEligible() const = 0;
		virtual bool IsMatchActiveForSlot(uint8_t slotBit) const = 0;
		virtual uint8_t GetGcSlotMask() const = 0;

		// Determinism & desync detection
		virtual bool GetDeterministicCalendarTicks(uint64_t& ticksOut) const noexcept = 0;
		virtual uint32_t ComputeGameplayChecksum(int32_t simFrame) = 0;
		virtual std::string DescribeGameplayState() const = 0;
		virtual std::string LookupGameplayChecksumTrace(int32_t simFrame) const = 0;
		virtual void ReseedMatchPrngNow() = 0;
		virtual void RequestReturnToCss() = 0;

		// Replay capture
		virtual void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
		                                    const Rollback::PadInput inputs[8],
		                                    const GameCube::PadStatus gcInputs[8],
		                                    uint32_t checksum) = 0;

		// Synthetic NNID/FPD (IOSU ACT/FPD)
		virtual uint32_t GetSyntheticPrincipalId() const = 0;
		virtual std::string GetSyntheticAccountId() const = 0;

		// Local controller routing & filtering
		virtual LocalPadSource GetActiveLocalPadSource() const = 0;
		virtual uint32_t GetActiveLocalGcPort() const = 0;
		virtual void SetActiveLocalGcPort(uint32_t /*port*/) noexcept {}
		virtual uint32_t GetActiveLocalKpadChannel() const { return 0u; }
		virtual bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
		                             float& lx, float& ly, float& rx, float& ry) = 0;
		virtual bool FilterKpadInput(int channel, uint8_t devType,
		                             uint32_t& hold, uint32_t& trig, uint32_t& release,
		                             float& lx, float& ly, float& rx, float& ry) = 0;
		virtual void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports) = 0;
		virtual void FilterGCAdapterPortsForAdapter(uint32_t adapterIndex,
		                                            std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports)
		{
			if (adapterIndex == 0u)
				FilterGCAdapterPorts(ports);
		}
		virtual void FilterSingleGcAdapterPort(uint32_t globalPort,
		                                       GameCube::PadStatus& pad,
		                                       uint8_t /*connectedPortMask*/)
		{
			const uint32_t adapterIndex = globalPort / static_cast<uint32_t>(GameCube::kNumPorts);
			const uint32_t subPort = globalPort % static_cast<uint32_t>(GameCube::kNumPorts);
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			ports[subPort] = pad;
			FilterGCAdapterPortsForAdapter(adapterIndex, ports);
			pad = ports[subPort];
		}
		// Offline match guest-frame-stepped GC sub-frame burst delay (1000 Hz 16-sample ring).
		// Returns true ONLY when active offline match delay replaced samples[0..inOutCount-1].
		virtual bool ApplyOfflineGcSubframePacket(uint32_t /*port*/,
		                                          GameCube::PadStatus* /*samples*/,
		                                          size_t& /*inOutCount*/,
		                                          size_t /*capacity*/) { return false; }
		// True while online menus (CSS, Stage Strike, modals, Practice waiting room) must
		// suppress physical GameCube Adapter #2 (ports 4..7) outside active 5-8P rollback.
		virtual bool ShouldBlockSecondaryGcAdapter() const { return false; }

		// Overlay UI
		virtual bool IsOverlayActive(bool padView) const = 0;
		virtual bool WantsOverlayRender(bool padView) const = 0;
		virtual void PrepareOverlay(bool /*padView*/, float /*presentX*/, float /*presentY*/,
		                            float /*presentW*/, float /*presentH*/,
		                            float /*windowW*/, float /*windowH*/) {}
		virtual void RenderOverlay(float windowWidth, float windowHeight, float fontSize) = 0;
		virtual float GetBottomRightReservedHeightPx(bool /*padView*/) const { return 0.0f; }
		virtual void ReleaseOverlayGpuResources() {}

		// Optional crossplay/input policy hooks (default false preserves upstream behavior)
		virtual bool UseRetailHpadClamp() const { return false; }
		virtual bool ShouldStripOnlineStartButton() const { return false; }
		virtual bool SuppressVpadInGcMode() const { return false; }
		virtual bool IsRumbleDisabled() const { return false; }
		virtual bool ShouldForceSyncPipelineCompile() const { return false; }
		virtual bool ShouldForceFullFrameMiiCaptureSync() const { return false; }
		// Lock-free GPU output-shader stage context flags (e.g. live Final Destination End_f).
		virtual uint32_t GetOutputShaderStageFlags() const noexcept { return 0u; }
		// True while remote peers are in an active online session (pause/speed/step hotkeys disabled).
		virtual bool IsOnlineSessionActive() const { return false; }

		// Interactive in-game chat (T hotkey + keyboard focus blocking)
		virtual bool HasActiveChat() const { return false; }
		virtual void ActivateChat() {}
		virtual int GetChatHotkeyWxCode() const { return 'T'; }
		virtual bool IsChatTyping() const { return false; }

		// Optional rollback-free audio lifecycle hooks (no-ops/false by default)
		virtual bool IsRollbackFreeAudioActive() const { return false; }
		virtual void OnRollbackMatchBegin(bool /*isGameplayMode*/, bool /*isFullRamVerify*/, uint32_t /*axIstThreadVa*/) {}
		virtual void OnRollbackMatchEnd() {}
		virtual void OnRollbackBaseSnapshotRestored() {}
		virtual void OnBeforeRollbackRestore(int32_t /*targetFrame*/) {}
		virtual void OnRollbackFrameBegin(int32_t /*frame*/, bool /*isResim*/) {}
		virtual void OnRollbackFrameEnd(int32_t /*frame*/, bool /*isResim*/) {}
		virtual void OnRollbackConfirmedFrame(int32_t /*confirmedFrame*/) {}
		virtual void CollectRollbackExcludedAudioRam(std::vector<std::pair<uint32_t, uint32_t>>& /*pageExcludedOut*/,
		                                             std::vector<std::pair<uint32_t, uint32_t>>& /*subPagePreservedOut*/) const {}
		virtual void CollectRollbackExcludedAudioThreads(std::vector<uint32_t>& /*threadGuestVasOut*/) const {}
		virtual size_t CopyRollbackExcludedAudioRawSpans(std::pair<uint32_t, uint32_t>* /*outSpans*/, size_t /*maxSpans*/) const { return 0u; }

		// Harness IPC dispatch
		virtual HarnessResult HandleHarnessCommand(const std::string& cmd, const picojson::object& args,
		                                           picojson::object& res, std::string& errOut) = 0;

		// Optional filesystem & save-data observation (default no-ops)
		virtual bool ShouldSuppressSdMountSource() const { return false; }
		virtual bool ShouldTrackSaveDataPath(std::string_view /*path*/) const { return false; }
		virtual void OnSaveDataRead(uint64_t /*filePos*/, const uint8_t* /*data*/, size_t /*len*/) {}
		virtual void OnSaveDataWriteBegin(const void* /*token*/, uint64_t /*filePos*/, uint8_t* /*data*/, size_t /*len*/) {}
		virtual void OnSaveDataWriteEnd(const void* /*token*/) {}
	};

	// Registry & dispatch helpers (safe no-ops when no plugin is armed for the current title).
	void RegisterBuiltinPlugins();
	void RegisterPlugin(IPlugin* plugin);
	IPlugin* GetActive();

	void OnTitleLoaded();
	void OnFrameBoundary(int32_t& coreIndex);
	void PrepareShutdownBeforeTitleStop();
	void Shutdown();

	bool IsGameplayRollbackEnabled();
	bool IsGameplayRollbackEligible();
	bool IsMatchActiveForSlot(uint8_t slotBit);
	uint8_t GetGcSlotMask();

	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept;
	uint32_t ComputeGameplayChecksum(int32_t simFrame);
	std::string DescribeGameplayState();
	std::string LookupGameplayChecksumTrace(int32_t simFrame);
	void ReseedMatchPrngNow();
	void RequestReturnToCss();

	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[8],
	                            const GameCube::PadStatus gcInputs[8],
	                            uint32_t checksum);

	uint32_t GetSyntheticPrincipalId();
	std::string GetSyntheticAccountId();

	LocalPadSource GetActiveLocalPadSource();
	uint32_t GetActiveLocalGcPort();
	void SetActiveLocalGcPort(uint32_t port) noexcept;
	uint32_t GetActiveLocalKpadChannel();
	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry);
	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports);
	void FilterGCAdapterPortsForAdapter(uint32_t adapterIndex,
	                                    std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports);
	void FilterSingleGcAdapterPort(uint32_t globalPort,
	                               GameCube::PadStatus& pad,
	                               uint8_t connectedPortMask);
	bool ApplyOfflineGcSubframePacket(uint32_t port, GameCube::PadStatus* samples,
	                                  size_t& inOutCount, size_t capacity);
	bool ShouldBlockSecondaryGcAdapter();

	bool IsOverlayActive(bool padView);
	bool WantsOverlayRender(bool padView);
	void PrepareOverlay(bool padView, float presentX, float presentY,
	                    float presentW, float presentH,
	                    float windowW, float windowH);
	void RenderOverlay(float windowWidth, float windowHeight, float fontSize);
	float GetBottomRightReservedHeightPx(bool padView);
	void ReleaseOverlayGpuResources();

	bool UseRetailHpadClamp();
	bool ShouldStripOnlineStartButton();
	bool SuppressVpadInGcMode();
	bool IsRumbleDisabled();
	bool ShouldForceSyncPipelineCompile();
	bool ShouldForceFullFrameMiiCaptureSync();
	uint32_t GetOutputShaderStageFlags() noexcept;
	bool IsOnlineSessionActive();
	bool HasActiveChat();
	void ActivateChat();
	int GetChatHotkeyWxCode();
	bool IsChatTyping();

	bool IsRollbackFreeAudioActive();
	void OnRollbackMatchBegin(bool isGameplayMode, bool isFullRamVerify, uint32_t axIstThreadVa);
	void OnRollbackMatchEnd();
	void OnRollbackBaseSnapshotRestored();
	void OnBeforeRollbackRestore(int32_t targetFrame);
	void OnRollbackFrameBegin(int32_t frame, bool isResim);
	void OnRollbackFrameEnd(int32_t frame, bool isResim);
	void OnRollbackConfirmedFrame(int32_t confirmedFrame);
	void CollectRollbackExcludedAudioRam(std::vector<std::pair<uint32_t, uint32_t>>& pageExcludedOut,
	                                     std::vector<std::pair<uint32_t, uint32_t>>& subPagePreservedOut);
	void CollectRollbackExcludedAudioThreads(std::vector<uint32_t>& threadGuestVasOut);
	size_t CopyRollbackExcludedAudioRawSpans(std::pair<uint32_t, uint32_t>* outSpans, size_t maxSpans);

	HarnessResult HandleHarnessCommand(const std::string& cmd, const picojson::object& args,
	                                   picojson::object& res, std::string& errOut);

	bool ShouldSuppressSdMountSource();
	bool ShouldTrackSaveDataPath(std::string_view path);
	void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len);
	void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len);
	void OnSaveDataWriteEnd(const void* token);
} // namespace OnlinePlugin
