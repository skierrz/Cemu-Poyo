// Environment access shared by the tests, with the same meaning on every platform.
#pragma once

#include <cstdlib>
#include <string>

namespace TestEnv
{
	// Unset and empty both read as "".
	inline std::string Get(const char* name)
	{
#if defined(_WIN32)
		char* raw = nullptr;
		size_t len = 0u;
		if (_dupenv_s(&raw, &len, name) != 0 || !raw)
			return {};
		std::string value(raw);
		std::free(raw);
		return value;
#else
		const char* raw = std::getenv(name);
		return raw ? std::string(raw) : std::string{};
#endif
	}

	// A null or empty value removes the variable: that is what _putenv_s does on Windows.
	inline void Set(const char* name, const char* value)
	{
#if defined(_WIN32)
		_putenv_s(name, value ? value : "");
#else
		if (value && value[0])
			::setenv(name, value, 1);
		else
			::unsetenv(name);
#endif
	}
} // namespace TestEnv
