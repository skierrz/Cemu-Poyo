#pragma once

#include <optional>
#include <string>
#include <unordered_map>

class LaunchSettings
{
public:
	// winmain
	static std::optional<int> HandleCommandline(const wchar_t* lpCmdLine);
	// wmain
	static std::optional<int> HandleCommandline(int argc, wchar_t* argv[]);
	// main (unix)
	static std::optional<int> HandleCommandline(int argc, char* argv[]);

	static std::optional<int> HandleCommandline(const std::vector<std::wstring>& args);

	static std::optional<fs::path> GetLoadFile() { return s_load_game_file; }
	static std::optional<uint64> GetLoadTitleID() {return s_load_title_id;}
	static std::optional<fs::path> GetMLCPath() { return s_mlc_path; }

	static std::optional<bool> RenderUpsideDownEnabled() { return s_render_upside_down; }
	static std::optional<bool> FullscreenEnabled() { return s_fullscreen; }

	static bool Verbose() { return s_verbose; }

	static bool ForwardConsoleLogging() { return s_forward_console_logging; }
	static std::optional<std::string> CosArgstr() { return s_cos_argstr; }
	static void ClearCosArgstr() { s_cos_argstr.reset(); }
	static std::unordered_map<fs::path, std::wstring>& CosMounts() { return s_cos_mounts; }

	static bool GDBStubEnabled() { return s_enable_gdbstub; }
	static bool OpenDebuggerEnabled() { return s_open_debugger; }
	static bool NSightModeEnabled() { return s_nsight_mode; }

	static bool ForceInterpreter() { return s_force_interpreter; };
	static bool ForceMultiCoreInterpreter() { return s_force_multicore_interpreter; }

	static std::optional<uint32> GetPersistentId() { return s_persistent_id; }

	static uint32 GetPPCRecLowerAddr() { return ppcRec_limitLowerAddr; };
	static uint32 GetPPCRecUpperAddr() { return ppcRec_limitUpperAddr; };

	// BrawlOnline.net launcher & harness integration options
	static std::optional<fs::path> GetBrawlOnlineUserDir() { return s_brawlonline_user_dir; }
	static std::optional<fs::path> GetBrawlOnlineDir() { return s_brawlonline_online_dir; }
	static std::optional<std::string> GetModsRoomJson() { return s_mods_room_json; }
	static std::optional<std::string> GetMachineSessionJson() { return s_machine_session_json; }
	static std::optional<uint16> GetHarnessPort() { return s_harness_port; }
	static std::optional<std::string> GetMatchmakingHost() { return s_mm_host; }
	static std::optional<uint16> GetMatchmakingPort() { return s_mm_port; }
	static bool UseDevServer() { return s_use_dev_server; }
	static std::optional<int> GetInputDelay() { return s_input_delay; }
	static std::optional<int> GetResimOptLevel() { return s_resim_opt_level; }
	static bool RollbackNetplayEnabled();
	static bool BootToCssEnabled() { return s_boot_to_css; }
	static bool CompetitiveRulesEnabled() { return s_competitive_rules; }
	static bool MuteAudioEnabled() { return s_mute_audio && !s_render_mode; }
	static bool RenderModeEnabled() { return s_render_mode; }
	static std::optional<uint32> GetRenderStartFrame() { return s_render_start_frame; }
	static std::optional<uint32> GetRenderEndFrame() { return s_render_end_frame; }
	static std::optional<fs::path> GetRenderOutputPath() { return s_render_output_path; }
	static std::optional<std::string> GetRenderPreset() { return s_render_preset; }
	static std::optional<fs::path> GetReplayCommFile();
	static std::optional<fs::path> GetLogFile() { return s_log_file; }
	static bool HasBrawlOnlineRollbackMode();
	static bool IsTrainingModpackLaunch();
	static bool IsForGloryEnabled();
	static bool IsForGloryOfflineOnlyLaunch();
	static bool ShouldPinOnlineConsoleLanguage();
	static std::optional<fs::path> GetForGloryConfigPath() { return s_forglory_config; }
	static std::optional<std::string> GetGcTriggerFixMode() { return s_gc_trigger_fix_mode; }
	static bool IsGcTriggerStockEmulationRequested() { return s_gc_trigger_stock_emulation; }
	static std::optional<fs::path> GetReplayFile();
	static std::optional<fs::path> GetReplayDir() { return s_replay_dir; }
	static std::optional<uint32> GetReplayStartFrame() { return s_replay_start_frame; }
	static std::optional<uint32> GetReplayEndFrame() { return s_replay_end_frame; }
	static bool ReplayExitOnEndEnabled() { return s_replay_exit_on_end; }
	static std::optional<fs::path> GetSpectateFile();
	static std::optional<bool> GetExplicitReplayRecordingEnabled();
	static bool IsReplayRecordingEnabled();
	static bool IsStreamGamesEnabled();
	static bool ConvertWuaEnabled() { return s_convert_wua; }
	static const std::vector<fs::path>& GetWuaInputs() { return s_wua_inputs; }
	static std::optional<fs::path> GetWuaOutput() { return s_wua_output; }

private:
	inline static std::optional<fs::path> s_load_game_file{};
	inline static std::optional<uint64> s_load_title_id{};
	inline static std::optional<fs::path> s_mlc_path{};

	inline static std::optional<fs::path> s_brawlonline_user_dir{};
	inline static std::optional<fs::path> s_brawlonline_online_dir{};
	inline static std::optional<std::string> s_mods_room_json{};
	inline static std::optional<std::string> s_machine_session_json{};
	inline static std::optional<uint16> s_harness_port{};
	inline static std::optional<std::string> s_mm_host{};
	inline static std::optional<uint16> s_mm_port{};
	inline static bool s_use_dev_server = false;
	inline static std::optional<int> s_input_delay{};
	inline static std::optional<int> s_resim_opt_level{};
	inline static bool s_rollback_netplay = false;
	inline static bool s_boot_to_css = false;
	inline static bool s_competitive_rules = false;
	inline static bool s_mute_audio = false;
	inline static std::optional<fs::path> s_log_file{};
	inline static bool s_forglory_mode = false;
	inline static bool s_training_modpack_mode = false;
	inline static std::optional<fs::path> s_forglory_config{};
	inline static std::optional<std::string> s_gc_trigger_fix_mode{};
	inline static bool s_gc_trigger_stock_emulation = false;
	inline static std::optional<fs::path> s_replay_file{};
	inline static std::optional<fs::path> s_replay_dir{};
	inline static std::optional<uint32> s_replay_start_frame{};
	inline static std::optional<uint32> s_replay_end_frame{};
	inline static bool s_replay_exit_on_end = false;
	inline static bool s_render_mode = false;
	inline static std::optional<uint32> s_render_start_frame{};
	inline static std::optional<uint32> s_render_end_frame{};
	inline static std::optional<fs::path> s_render_output_path{};
	inline static std::optional<std::string> s_render_preset{};
	inline static std::optional<fs::path> s_replay_comm_file{};
	inline static std::optional<fs::path> s_spectate_file{};
	inline static bool s_convert_wua = false;
	inline static std::vector<fs::path> s_wua_inputs{};
	inline static std::optional<fs::path> s_wua_output{};

	inline static std::optional<bool> s_render_upside_down{};
	inline static std::optional<bool> s_fullscreen{};

	inline static bool s_verbose = false;

	inline static bool s_forward_console_logging = false;
	inline static std::optional<std::string> s_cos_argstr{};
	inline static std::unordered_map<fs::path, std::wstring> s_cos_mounts{};

	inline static bool s_enable_gdbstub = false;
	inline static bool s_open_debugger = false;
	inline static bool s_nsight_mode = false;

	inline static bool s_force_interpreter = false;
	inline static bool s_force_multicore_interpreter = false;
	
	inline static std::optional<uint32> s_persistent_id{};

	// for recompiler debugging
	inline static uint32 ppcRec_limitLowerAddr{};
	inline static uint32 ppcRec_limitUpperAddr{};

	static bool ExtractorTool(std::wstring_view wud_path, std::string_view output_path, std::wstring_view log_path);
};
