#pragma once
#include <cstdint>

namespace chrysalis::display {

bool applyScreenFit(int operationMode = -1);
// Live Horizon ICommonStateGetter::GetOperationMode (cmd 5) query — main thread only.
// Necessary in QLaunch because appletMainLoop() is owned by the daemon, leaving libnx's
// cached appletGetOperationMode() stale after live dock/undock transitions!
int queryLiveOperationMode();
void setLiveOperationMode(int operationMode);
int cachedLiveOperationMode();
bool notifyOmmTvSettingsChanged();
bool readTvUnderscan(uint32_t& outUnderscan);
bool setTvUnderscanAndApply(uint32_t underscan);

// Set true by ChrysalisApp::onDestroy() if Discord background threads were still
// lingering on exit so main() skips curl_global_cleanup()/socketExit() (C5 fix).
void setLingeringNetworkThreads(bool lingering);
bool hasLingeringNetworkThreads();

// Standalone NRO OTA "Restart Now" handoff: exits cleanly through main() so
// romfsExit() + .nro.new promotion + fsdevCommitDevice("sdmc") run before reboot.
void requestPendingRebootAfterExit();
bool hasPendingRebootAfterExit();

} // namespace chrysalis::display
