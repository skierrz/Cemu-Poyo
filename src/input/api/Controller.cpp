#include "input/api/Controller.h"
#include "config/CemuConfig.h"
#include "WindowSystem.h"

ControllerBase::ControllerBase(std::string_view uuid, std::string_view display_name)
	: m_uuid{uuid}, m_display_name{display_name}
{
}

inline void apply_axis_button(ControllerButtonState& buttons, const glm::vec2& axis, int flag)
{
	if (axis.x < -ControllerState::kAxisThreshold)
		buttons.SetButtonState(flag + (kAxisXN - kAxisXP), true);
	else if (axis.x > ControllerState::kAxisThreshold)
		buttons.SetButtonState(flag, true);

	if (axis.y < -ControllerState::kAxisThreshold)
		buttons.SetButtonState(flag + 1 + (kAxisXN - kAxisXP), true);
	else if (axis.y > ControllerState::kAxisThreshold)
		buttons.SetButtonState(flag + 1, true);
}

ControllerState ControllerBase::update_state()
{
	ControllerState prev_state{};
	ControllerState next_state{};
	{
		std::scoped_lock state_lock(m_state_mutex);
		if (!m_is_calibrated)
			calibrate_locked();

		ControllerState result = raw_state();

		// ignore default buttons
		result.buttons.UnsetButtons(m_default_state.buttons);
		// apply deadzone and range and ignore default axis values
		auto settings = get_settings();
		apply_axis_setting(result.axis, m_default_state.axis, settings.axis);
		apply_axis_setting(result.rotation, m_default_state.rotation, settings.rotation);
		apply_trigger_setting(result.trigger, m_default_state.trigger, settings.trigger);

		apply_axis_button(result.buttons, result.axis, kAxisXP);
		apply_axis_button(result.buttons, result.rotation, kRotationXP);
		apply_axis_button(result.buttons, result.trigger, kTriggerXP);

		ControllerState next_copy(result);
		next_state = std::move(next_copy);
		prev_state = std::move(m_last_state);
		m_last_state = std::move(result);
	}

	WindowSystem::CaptureInput(next_state, prev_state);
	return next_state;
}

void ControllerBase::apply_axis_setting(glm::vec2& axis, const glm::vec2& default_value,
                                        const AxisSetting& setting) const
{
	constexpr float kMaxValue = 1.0f + ControllerState::kMinAxisValue;
	if (std::isfinite(axis.x) && std::isfinite(axis.y) &&
	    std::isfinite(default_value.x) && std::isfinite(default_value.y) &&
	    std::isfinite(setting.deadzone) && setting.deadzone >= 0.0f && setting.deadzone < 1.0f)
	{
		auto normalizeAxis1D = [](float v, float def) -> float {
			const float scaleDenom = (v < def) ? (kMaxValue + def) : (kMaxValue - def);
			if (!std::isfinite(scaleDenom) || scaleDenom <= 0.0f)
				return 0.0f;
			const float norm = (v - def) / scaleDenom;
			return std::isfinite(norm) ? norm : 0.0f;
		};
		axis.x = normalizeAxis1D(axis.x, default_value.x);
		axis.y = normalizeAxis1D(axis.y, default_value.y);

		const float len = length(axis);
		const float denom = kMaxValue - setting.deadzone;
		const float safeRange = (std::isfinite(setting.range) && setting.range > 0.0f) ? setting.range : 0.0f;
		if (std::isfinite(len) && len >= setting.deadzone && denom > 0.0f)
		{
			// Apply Scaled Radial Dead Zone first, then range scaling, clamped to unit radius.
			// Scaling before subtracting deadzone caused sign inversion for range < 1.0 near the
			// deadzone edge and a discontinuous jump at the deadzone edge for range > 1.0 (#165).
			if (len > 0.0f)
			{
				axis = normalize(axis);
				float scaledLen = ((len - setting.deadzone) / denom) * safeRange;
				scaledLen = std::clamp(scaledLen, 0.0f, 1.0f);
				axis *= scaledLen;
			}

			if (axis.x != 0 || axis.y != 0)
			{
				if (std::abs(axis.x) < ControllerState::kMinAxisValue)
					axis.x = (axis.x < 0.0f) ? -ControllerState::kMinAxisValue : ControllerState::kMinAxisValue;

				if (std::abs(axis.y) < ControllerState::kMinAxisValue)
					axis.y = (axis.y < 0.0f) ? -ControllerState::kMinAxisValue : ControllerState::kMinAxisValue;
			}

			return;
		}
	}

	axis = {0, 0};
}

void ControllerBase::apply_trigger_setting(glm::vec2& trigger, const glm::vec2& default_value,
                                           const AxisSetting& setting) const
{
	// Apply independent 1D per-axis deadzone and range scaling to left (x) and right (y) triggers.
	// Treating (triggerL, triggerR) as a 2D radial vector allowed holding one trigger (e.g. ZR=1.0)
	// to push vector length past the deadzone and completely defeat the other trigger's deadzone.
	constexpr float kMaxValue = 1.0f + ControllerState::kMinAxisValue;
	if (!std::isfinite(setting.deadzone) || setting.deadzone < 0.0f || setting.deadzone >= 1.0f)
	{
		trigger = {0, 0};
		return;
	}
	const float denom = kMaxValue - setting.deadzone;
	const float safeRange = (std::isfinite(setting.range) && setting.range > 0.0f) ? setting.range : 0.0f;

	auto apply1D = [&](float v, float def) -> float {
		if (!std::isfinite(v) || !std::isfinite(def) || denom <= 0.0f)
			return 0.0f;
		const float scaleDenom = (v < def) ? (kMaxValue + def) : (kMaxValue - def);
		if (!std::isfinite(scaleDenom) || scaleDenom <= 0.0f)
			return 0.0f;
		const float norm = (v - def) / scaleDenom;
		const float absNorm = std::abs(norm);
		if (!std::isfinite(absNorm) || absNorm < setting.deadzone)
			return 0.0f;
		float scaled = ((absNorm - setting.deadzone) / denom) * safeRange;
		scaled = std::clamp(scaled, 0.0f, 1.0f);
		if (scaled > 0.0f && scaled < ControllerState::kMinAxisValue)
			scaled = ControllerState::kMinAxisValue;
		return (norm < 0.0f) ? -scaled : scaled;
	};

	trigger.x = apply1D(trigger.x, default_value.x);
	trigger.y = apply1D(trigger.y, default_value.y);
}

bool ControllerBase::operator==(const ControllerBase& c) const
{
	return api() == c.api() && uuid() == c.uuid();
}

bool ControllerBase::is_calibrated() const
{
	std::scoped_lock state_lock(m_state_mutex);
	return m_is_calibrated;
}

bool ControllerBase::is_button_down(uint64 button) const
{
	std::scoped_lock state_lock(m_state_mutex);
	return m_last_state.buttons.GetButtonState(static_cast<uint32>(button));
}

float ControllerBase::get_axis_value(uint64 button) const
{
	std::scoped_lock state_lock(m_state_mutex);
	if (button <= kButtonNoneAxisMAX || button >= kButtonMAX || !has_axis())
		return m_last_state.buttons.GetButtonState(static_cast<uint32>(button)) ? 1.0f : 0.0f;

	switch (button)
	{
	case kAxisXP:
		return std::max(0.0f, m_last_state.axis.x);
	case kAxisXN:
		return std::max(0.0f, -m_last_state.axis.x);
	case kAxisYP:
		return std::max(0.0f, m_last_state.axis.y);
	case kAxisYN:
		return std::max(0.0f, -m_last_state.axis.y);

	case kRotationXP:
		return std::max(0.0f, m_last_state.rotation.x);
	case kRotationXN:
		return std::max(0.0f, -m_last_state.rotation.x);
	case kRotationYP:
		return std::max(0.0f, m_last_state.rotation.y);
	case kRotationYN:
		return std::max(0.0f, -m_last_state.rotation.y);

	case kTriggerXP:
		return std::max(0.0f, m_last_state.trigger.x);
	case kTriggerXN:
		return std::max(0.0f, -m_last_state.trigger.x);
	case kTriggerYP:
		return std::max(0.0f, m_last_state.trigger.y);
	case kTriggerYN:
		return std::max(0.0f, -m_last_state.trigger.y);
	}

	return 0;
}

const ControllerState& ControllerBase::calibrate_locked()
{
	m_default_state = raw_state();
	m_is_calibrated = is_connected();
	return m_default_state;
}

const ControllerState& ControllerBase::calibrate()
{
	std::scoped_lock state_lock(m_state_mutex);
	return calibrate_locked();
}

const ControllerState& ControllerBase::get_default_state()
{
	std::scoped_lock state_lock(m_state_mutex);
	return m_is_calibrated ? m_default_state : calibrate_locked();
}


std::string ControllerBase::get_button_name(uint64 button) const
{
	switch (button)
	{
	case kButtonZL: return "ZL";
	case kButtonZR: return "ZR";

	case kButtonUp: return "DPAD-Up";
	case kButtonDown: return "DPAD-Down";
	case kButtonLeft: return "DPAD-Left";
	case kButtonRight: return "DPAD-Right";

	case kAxisXP: return "X-Axis+";
	case kAxisYP: return "Y-Axis+";

	case kAxisXN: return "X-Axis-";
	case kAxisYN: return "Y-Axis-";

	case kRotationXP: return "X-Rotation+";
	case kRotationYP: return "Y-Rotation+";

	case kRotationXN: return "X-Rotation-";
	case kRotationYN: return "Y-Rotation-";

	case kTriggerXP: return "X-Trigger+";
	case kTriggerYP: return "Y-Trigger+";

	case kTriggerXN: return "X-Trigger-";
	case kTriggerYN: return "y-Trigger-";
	}

	return fmt::format("Button {}", (uint64)button);
}

ControllerBase::Settings ControllerBase::get_settings() const
{
	std::scoped_lock lock(m_settings_mutex);
	return m_settings;
}

void ControllerBase::set_settings(const Settings& settings)
{
	std::scoped_lock lock(m_settings_mutex);
	m_settings = settings;
}

void ControllerBase::set_axis_settings(const AxisSetting& settings)
{
	std::scoped_lock lock(m_settings_mutex);
	m_settings.axis = settings;
}

void ControllerBase::set_rotation_settings(const AxisSetting& settings)
{
	std::scoped_lock lock(m_settings_mutex);
	m_settings.rotation = settings;
}

void ControllerBase::set_trigger_settings(const AxisSetting& settings)
{
	std::scoped_lock lock(m_settings_mutex);
	m_settings.trigger = settings;
}

void ControllerBase::set_rumble(float rumble)
{
	std::scoped_lock lock(m_settings_mutex);
	m_settings.rumble = rumble;
}

void ControllerBase::set_use_motion(bool state)
{
	std::scoped_lock lock(m_settings_mutex);
	m_settings.motion = state;
}
