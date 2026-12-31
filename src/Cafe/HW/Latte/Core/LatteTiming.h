#pragma once

void LatteTiming_setCustomVsyncFrequency(sint32 frequency);
void LatteTiming_disableCustomVsyncFrequency();
bool LatteTiming_getCustomVsyncFrequency(sint32& customFrequency);

void LatteTiming_EnableHostDrivenVSync();
// Waits for any in-flight host-driven VSync callback (VsyncDriver thread) that entered
// before Rollback::IsActive() became true to finish touching guest queues.
void LatteTiming_WaitHostVsyncIdle() noexcept;