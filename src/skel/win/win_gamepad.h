#pragma once

#if defined(_WIN32) && (defined(RW_D3D9) || defined(RWLIBS))

class CPad;

void WinGamepad_Init(void *dinput8, void *hwnd);
void WinGamepad_Shutdown(void);
void WinGamepad_OnDeviceChange(void);

// Polls mapped non-XInput DirectInput gamepads (PS4 DualShock 4, PS5 DualSense,
// and any other controller listed in gamecontrollerdb.txt).
// If handleShake is true, also updates/ticks pad->ShakeDur and drives USB HID rumble.
// Returns true if a mapped DirectInput pad produced input this frame.
bool WinGamepad_UpdatePad(int padIndex, CPad *pad, bool handleShake);

// Immediately stops any active USB HID rumble on the given pad slot.
void WinGamepad_StopShake(int padIndex);

// Scans connected non-XInput DirectInput pads for any pressed button or trigger.
// If one is pressed, promotes it to slot 0 and returns its display name (or nullptr).
const char *WinGamepad_DetectActive(void);

// Returns the display name of the connected DirectInput pad at padIndex, or nullptr.
const char *WinGamepad_GetName(int padIndex);

#endif
