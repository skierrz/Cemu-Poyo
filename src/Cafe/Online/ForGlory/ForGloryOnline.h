#pragma once

// Thin 4Glory Smash 4 Online plugin entry point behind OnlinePlugin::IPlugin.
// Mounts the standardized dual-engine libs/smash4_online/ library and libwiiunet
// transport cleanly without colliding with Bella's BrawlOnline/Smash4Online plugin.

namespace OnlinePlugin
{
	class IPlugin;
}

namespace ForGloryOnline
{
	// True when --4glory / --4glory-config or FORGLORY_ONLINE=1 / FORGLORY_MODE is active.
	bool IsEnabledByLaunchConfig() noexcept;

	// Returns the singleton OnlinePlugin::IPlugin mounting libs/smash4_online/.
	OnlinePlugin::IPlugin* GetPlugin();
} // namespace ForGloryOnline
