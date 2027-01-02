#include "Cemu/Logging/CemuLogging.h"

#if BOOST_OS_LINUX || BOOST_OS_BSD
#include <gio/gio.h>
#include <optional>
#elif BOOST_OS_MACOS
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <mutex>
#elif defined(HAS_SDL)
#include <SDL3/SDL.h>
#endif

class ScreenSaver
{
#if BOOST_OS_LINUX || BOOST_OS_BSD
	// SDL is built without its X11 and Wayland video drivers here (vcpkg.json), so it cannot do this. The desktop can:
	// it holds the screen saver back until it is told otherwise or this process leaves the session bus.
  public:
	static void SetInhibit(bool inhibit)
	{
		// The state below belongs to the main thread, and so do GIO's callbacks.
		g_main_context_invoke(nullptr, inhibit ? OnRequest<true> : OnRequest<false>, nullptr);
	}

  private:
	static constexpr const char* kService = "org.freedesktop.ScreenSaver";
	static constexpr const char* kPath = "/org/freedesktop/ScreenSaver";

	static inline bool s_wanted = false;
	static inline bool s_requestPending = false;
	static inline std::optional<guint32> s_cookie; // identifies the inhibition to the desktop, while there is one

	template<bool TInhibit>
	static gboolean OnRequest(gpointer)
	{
		s_wanted = TInhibit;
		Update();
		return G_SOURCE_REMOVE;
	}

	static void Update()
	{
		// While a request is pending there is no cookie to give back yet. OnInhibited() comes back here.
		if (s_requestPending || s_wanted == s_cookie.has_value())
			return;
		GError* error = nullptr;
		GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
		if (!bus)
		{
			LogFailure(error);
			return;
		}
		if (s_wanted)
		{
			s_requestPending = true;
			g_dbus_connection_call(bus, kService, kPath, kService, "Inhibit", g_variant_new("(ss)", "Cemu", "Playing a game"),
				G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, OnInhibited, nullptr);
		}
		else
		{
			g_dbus_connection_call(bus, kService, kPath, kService, "UnInhibit", g_variant_new("(u)", *s_cookie),
				nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
			s_cookie.reset();
		}
		g_object_unref(bus);
	}

	static void OnInhibited(GObject* bus, GAsyncResult* result, gpointer)
	{
		s_requestPending = false;
		GError* error = nullptr;
		GVariant* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(bus), result, &error);
		if (!reply)
		{
			LogFailure(error);
			return;
		}
		guint32 cookie = 0;
		g_variant_get(reply, "(u)", &cookie);
		s_cookie = cookie;
		g_variant_unref(reply);
		Update();
	}

	static void LogFailure(GError* error)
	{
		cemuLog_log(LogType::Force, "Could not disable screen saver: {}", error ? error->message : "unknown error");
		g_clear_error(&error);
	}
#elif BOOST_OS_MACOS
  public:
	static void SetInhibit(bool inhibit)
	{
		std::lock_guard lk(s_mtx);
		if (inhibit)
		{
			if (s_hasAssertion)
				return;
			CFStringRef reason = CFSTR("Playing a game in 4Glory");
			const IOReturn rc = IOPMAssertionCreateWithName(
				kIOPMAssertionTypePreventUserIdleDisplaySleep,
				kIOPMAssertionLevelOn,
				reason,
				&s_assertionId);
			if (rc == kIOReturnSuccess)
				s_hasAssertion = true;
			else
				cemuLog_log(LogType::Force, "Could not disable macOS display sleep (IOReturn={})", static_cast<int>(rc));
		}
		else if (s_hasAssertion)
		{
			(void)IOPMAssertionRelease(s_assertionId);
			s_assertionId = 0;
			s_hasAssertion = false;
		}
	}

  private:
	static inline std::mutex s_mtx;
	static inline IOPMAssertionID s_assertionId = 0;
	static inline bool s_hasAssertion = false;
#elif defined(HAS_SDL)
  public:
	static void SetInhibit(bool inhibit)
	{
		bool* inhibitArg = new bool(inhibit);

		if (!SDL_RunOnMainThread(SetInhibitCallback, inhibitArg, false))
		{
			delete inhibitArg;
			cemuLog_log(LogType::Force, "Failed to schedule screen saver logic on main thread: {}", SDL_GetError());
		}
	}

  private:
	static void SDLCALL SetInhibitCallback(void* userdata)
	{
		if (!userdata)
		{
			return;
		}

		auto* inhibitArg = static_cast<bool*>(userdata);
		bool inhibit = *inhibitArg;
		delete inhibitArg;

		if (SDL_WasInit(SDL_INIT_VIDEO) == 0)
		{
			if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
			{
				cemuLog_log(LogType::Force, "Could not disable screen saver (SDL video subsystem initialization error: {})", SDL_GetError());
				return;
			}
		}

		if (inhibit)
		{
			if (!SDL_DisableScreenSaver())
			{
				cemuLog_log(LogType::Force, "Could not disable screen saver: {}", SDL_GetError());
			}
			else if (SDL_ScreenSaverEnabled())
			{
				cemuLog_log(LogType::Force, "Could not verify if screen saver was disabled (`SDL_IsScreenSaverEnabled()` returned true)");
			}
		}
		else
		{
			if (!SDL_EnableScreenSaver())
			{
				cemuLog_log(LogType::Force, "Could not enable screen saver: {}", SDL_GetError());
			}
			else if (!SDL_ScreenSaverEnabled())
			{
				cemuLog_log(LogType::Force, "Could not verify if screen saver was re-enabled (`SDL_IsScreenSaverEnabled()` returned false)");
			}
		}
	}
#else
  public:
	static void SetInhibit(bool /*inhibit*/)
	{
	}
#endif
};
