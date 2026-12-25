#if defined(_WIN32) && (defined(RW_D3D9) || defined(RWLIBS))

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <string>
#include <vector>
#include <algorithm>

extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

#pragma comment(lib, "hid.lib")

#define WITHDINPUT
#include "common.h"
#include "Pad.h"
#include "Timer.h"
#include "Frontend.h"
#include "win_gamepad.h"

namespace {

enum BindSourceType {
	BIND_NONE = 0,
	BIND_BUTTON,
	BIND_AXIS,
	BIND_HAT
};

struct InputBind {
	BindSourceType type;
	int index;       // button index, sorted axis index, or POV hat index
	int hatMask;     // 1=Up, 2=Right, 4=Down, 8=Left
	int axisSign;    // 0=full (-1..1), +1=positive half (+a), -1=negative half (-a)
	bool invert;     // trailing '~'

	InputBind() : type(BIND_NONE), index(0), hatMask(0), axisSign(0), invert(false) {}
};

struct GamepadMapping {
	uint16 vid;
	uint16 pid;
	char name[128];

	InputBind a, b, x, y;
	InputBind leftShoulder, rightShoulder;
	InputBind back, start, touchpad;
	InputBind leftStick, rightStick;
	InputBind dpadUp, dpadDown, dpadLeft, dpadRight;
	InputBind leftTrigger, rightTrigger;
	InputBind leftX, leftY, rightX, rightY;
};

enum HidRumbleType {
	RUMBLE_NONE = 0,
	RUMBLE_DS4_USB,
	RUMBLE_DUALSENSE_USB
};

static const int MAX_DINPUT_PADS = 8;
static const int MAX_DINPUT_AXES = 16;

struct DInputPad {
	LPDIRECTINPUTDEVICE8 device;
	GUID instanceGuid;
	uint16 vid;
	uint16 pid;
	char name[128];
	GamepadMapping mapping;
	bool hasMapping;
	bool isSonyPlayStation;

	DWORD axisOfs[MAX_DINPUT_AXES];
	int numAxes;

	bool seenLeftTrigger;
	bool seenRightTrigger;

	// Optional USB HID rumble (DS4 / DualSense USB only; Bluetooth is skipped so
	// Windows DirectInput stays in standard HID input report mode 0x01)
	HANDLE hidHandle;
	OVERLAPPED hidOverlapped;
	bool hidWritePending;
	HidRumbleType rumbleType;
	uint8 lastMotor;
	DWORD lastRumbleTick;

	DInputPad()
		: device(nullptr), vid(0), pid(0), hasMapping(false), isSonyPlayStation(false),
		  numAxes(0), seenLeftTrigger(false), seenRightTrigger(false),
		  hidHandle(INVALID_HANDLE_VALUE), hidWritePending(false),
		  rumbleType(RUMBLE_NONE), lastMotor(0), lastRumbleTick(0)
	{
		memset(&instanceGuid, 0, sizeof(instanceGuid));
		memset(name, 0, sizeof(name));
		memset(axisOfs, 0, sizeof(axisOfs));
		memset(&hidOverlapped, 0, sizeof(hidOverlapped));
	}
};

struct VidPid {
	uint16 vid;
	uint16 pid;
};

struct HidDeviceEntry {
	uint16 vid;
	uint16 pid;
	bool isXInput;
	char path[512];
};

static LPDIRECTINPUT8 g_dinput = nullptr;
static HWND g_hwnd = nullptr;
static std::vector<GamepadMapping> g_mappings;
static DInputPad g_pads[MAX_DINPUT_PADS];
static int g_numPads = 0;
static bool g_dbLoaded = false;
static bool g_needReEnum = false;
static DWORD g_lastDeviceChangeTick = 0;

static int HexNibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static bool ParseHexByte(const char *s, uint8 &out)
{
	int hi = HexNibble(s[0]);
	int lo = HexNibble(s[1]);
	if (hi < 0 || lo < 0)
		return false;
	out = (uint8)((hi << 4) | lo);
	return true;
}

static bool ContainsCaseInsensitive(const char *haystack, const char *needle)
{
	size_t nlen = strlen(needle);
	if (nlen == 0) return true;
	for (const char *p = haystack; *p; ++p) {
		size_t i = 0;
		while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
			++i;
		if (i == nlen)
			return true;
	}
	return false;
}

static bool ParseHex4AfterTag(const char *str, const char *tag, uint16 &out)
{
	size_t tlen = strlen(tag);
	for (const char *p = str; *p; ++p) {
		size_t i = 0;
		while (i < tlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)tag[i]))
			++i;
		if (i == tlen) {
			const char *h = p + tlen;
			int n0 = HexNibble(h[0]);
			int n1 = HexNibble(h[1]);
			int n2 = HexNibble(h[2]);
			int n3 = HexNibble(h[3]);
			if (n0 >= 0 && n1 >= 0 && n2 >= 0 && n3 >= 0) {
				out = (uint16)((n0 << 12) | (n1 << 8) | (n2 << 4) | n3);
				return true;
			}
		}
	}
	return false;
}

static bool ParseBindValue(const char *val, InputBind &out)
{
	out = InputBind();
	if (!val || !*val)
		return false;

	const char *p = val;
	if (*p == '+') {
		out.axisSign = 1;
		++p;
	} else if (*p == '-') {
		out.axisSign = -1;
		++p;
	}

	if (*p == 'b') {
		out.type = BIND_BUTTON;
		out.index = atoi(p + 1);
		return out.index >= 0 && out.index < 128;
	}
	if (*p == 'h') {
		out.type = BIND_HAT;
		const char *dot = strchr(p + 1, '.');
		if (!dot)
			return false;
		out.index = atoi(p + 1);
		out.hatMask = atoi(dot + 1);
		return out.index >= 0 && out.index < 4 && out.hatMask != 0;
	}
	if (*p == 'a') {
		out.type = BIND_AXIS;
		char *endPtr = nullptr;
		out.index = (int)strtol(p + 1, &endPtr, 10);
		if (endPtr && *endPtr == '~')
			out.invert = true;
		return out.index >= 0 && out.index < MAX_DINPUT_AXES;
	}
	return false;
}

static bool ParseMappingLine(const char *line, GamepadMapping &out)
{
	while (*line == ' ' || *line == '\t' || *line == '\r' || *line == '\n')
		++line;
	if (*line == '\0' || *line == '#')
		return false;

	// Only accept Windows mappings (or lines without a platform tag, e.g. SDL_GAMECONTROLLERCONFIG)
	bool hasPlatformTag = strstr(line, "platform:") != nullptr;
	if (hasPlatformTag && strstr(line, "platform:Windows") == nullptr)
		return false;

	const char *comma1 = strchr(line, ',');
	if (!comma1 || (comma1 - line) < 32)
		return false;

	uint8 guidBytes[16];
	for (int i = 0; i < 16; ++i) {
		if (!ParseHexByte(line + i * 2, guidBytes[i]))
			return false;
	}

	// SDL Windows DirectInput GUID layout:
	// bytes 0..1: bus (0x0003 USB / 0x0005 BT), bytes 2..3: CRC or 0,
	// bytes 4..5: VID (LE), bytes 8..9: PID (LE)
	uint16 vid = (uint16)(guidBytes[4] | (guidBytes[5] << 8));
	uint16 pid = (uint16)(guidBytes[8] | (guidBytes[9] << 8));
	if (vid == 0 && pid == 0)
		return false;

	const char *comma2 = strchr(comma1 + 1, ',');
	if (!comma2)
		return false;

	out = GamepadMapping();
	out.vid = vid;
	out.pid = pid;

	size_t nameLen = (size_t)(comma2 - (comma1 + 1));
	if (nameLen >= sizeof(out.name))
		nameLen = sizeof(out.name) - 1;
	memcpy(out.name, comma1 + 1, nameLen);
	out.name[nameLen] = '\0';

	bool anyBind = false;
	const char *p = comma2 + 1;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == ',')
			++p;
		if (*p == '\0' || *p == '\r' || *p == '\n')
			break;

		const char *next = p;
		while (*next && *next != ',' && *next != '\r' && *next != '\n')
			++next;

		const char *colon = nullptr;
		for (const char *c = p; c < next; ++c) {
			if (*c == ':') {
				colon = c;
				break;
			}
		}

		if (colon && colon > p && colon + 1 < next) {
			char key[32];
			char val[32];
			size_t klen = (size_t)(colon - p);
			size_t vlen = (size_t)(next - (colon + 1));
			if (klen < sizeof(key) && vlen < sizeof(val)) {
				memcpy(key, p, klen);
				key[klen] = '\0';
				memcpy(val, colon + 1, vlen);
				val[vlen] = '\0';

				InputBind bind;
				if (ParseBindValue(val, bind)) {
					if (strcmp(key, "a") == 0) { out.a = bind; anyBind = true; }
					else if (strcmp(key, "b") == 0) { out.b = bind; anyBind = true; }
					else if (strcmp(key, "x") == 0) { out.x = bind; anyBind = true; }
					else if (strcmp(key, "y") == 0) { out.y = bind; anyBind = true; }
					else if (strcmp(key, "leftshoulder") == 0) { out.leftShoulder = bind; anyBind = true; }
					else if (strcmp(key, "rightshoulder") == 0) { out.rightShoulder = bind; anyBind = true; }
					else if (strcmp(key, "back") == 0) { out.back = bind; anyBind = true; }
					else if (strcmp(key, "start") == 0) { out.start = bind; anyBind = true; }
					else if (strcmp(key, "touchpad") == 0) { out.touchpad = bind; }
					else if (strcmp(key, "leftstick") == 0) { out.leftStick = bind; anyBind = true; }
					else if (strcmp(key, "rightstick") == 0) { out.rightStick = bind; anyBind = true; }
					else if (strcmp(key, "dpup") == 0) { out.dpadUp = bind; anyBind = true; }
					else if (strcmp(key, "dpdown") == 0) { out.dpadDown = bind; anyBind = true; }
					else if (strcmp(key, "dpleft") == 0) { out.dpadLeft = bind; anyBind = true; }
					else if (strcmp(key, "dpright") == 0) { out.dpadRight = bind; anyBind = true; }
					else if (strcmp(key, "lefttrigger") == 0) { out.leftTrigger = bind; anyBind = true; }
					else if (strcmp(key, "righttrigger") == 0) { out.rightTrigger = bind; anyBind = true; }
					else if (strcmp(key, "leftx") == 0) { out.leftX = bind; anyBind = true; }
					else if (strcmp(key, "lefty") == 0) { out.leftY = bind; anyBind = true; }
					else if (strcmp(key, "rightx") == 0) { out.rightX = bind; anyBind = true; }
					else if (strcmp(key, "righty") == 0) { out.rightY = bind; anyBind = true; }
				}
			}
		}

		p = next;
	}

	return anyBind;
}

static void AddBuiltinPlayStationMappings()
{
	// Built-in fallbacks in case gamecontrollerdb.txt is missing or moved.
	static const char *kBuiltins[] = {
		"030000004c050000c405000000000000,PS4 Controller,a:b1,b:b2,back:b8,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b12,leftshoulder:b4,leftstick:b10,lefttrigger:a3,leftx:a0,lefty:a1,rightshoulder:b5,rightstick:b11,righttrigger:a4,rightx:a2,righty:a5,start:b9,touchpad:b13,x:b0,y:b3,platform:Windows,",
		"030000004c050000cc09000000000000,PS4 Controller,a:b1,b:b2,back:b8,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b12,leftshoulder:b4,leftstick:b10,lefttrigger:a3,leftx:a0,lefty:a1,rightshoulder:b5,rightstick:b11,righttrigger:a4,rightx:a2,righty:a5,start:b9,touchpad:b13,x:b0,y:b3,platform:Windows,",
		"030000004c050000a00b000000000000,PS4 Controller,a:b1,b:b2,back:b8,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b12,leftshoulder:b4,leftstick:b10,lefttrigger:a3,leftx:a0,lefty:a1,rightshoulder:b5,rightstick:b11,righttrigger:a4,rightx:a2,righty:a5,start:b9,touchpad:b13,x:b0,y:b3,platform:Windows,",
		"030000004c050000e60c000000000000,PS5 Controller,a:b1,b:b2,back:b8,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b12,leftshoulder:b4,leftstick:b10,lefttrigger:a3,leftx:a0,lefty:a1,rightshoulder:b5,rightstick:b11,righttrigger:a4,rightx:a2,righty:a5,start:b9,touchpad:b13,x:b0,y:b3,platform:Windows,",
		"030000004c050000f20d000000000000,PS5 Controller,a:b1,b:b2,back:b8,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b12,leftshoulder:b4,leftstick:b10,lefttrigger:a3,leftx:a0,lefty:a1,rightshoulder:b5,rightstick:b11,righttrigger:a4,rightx:a2,righty:a5,start:b9,touchpad:b13,x:b0,y:b3,platform:Windows,",
		"030000004c0500005f0e000000000000,PS5 Access Controller,a:b1,b:b2,back:b8,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b12,leftshoulder:b4,leftstick:b10,lefttrigger:a3,leftx:a0,lefty:a1,rightshoulder:b5,rightstick:b11,righttrigger:a4,rightx:a2,righty:a5,start:b9,touchpad:b13,x:b0,y:b3,platform:Windows,",
		"030000004c0500006802000000000000,PS3 Controller,a:b2,b:b1,back:b9,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b12,leftshoulder:b6,leftstick:b10,lefttrigger:a3~,leftx:a0,lefty:a1,rightshoulder:b7,rightstick:b11,righttrigger:a4~,rightx:a2,righty:a5,start:b8,x:b3,y:b0,platform:Windows,"
	};

	for (size_t i = 0; i < sizeof(kBuiltins) / sizeof(kBuiltins[0]); ++i) {
		GamepadMapping m;
		if (ParseMappingLine(kBuiltins[i], m))
			g_mappings.push_back(m);
	}
}

static void LoadMappingsFromBuffer(const char *buf)
{
	const char *line = buf;
	while (*line) {
		const char *eol = strchr(line, '\n');
		std::string s = eol ? std::string(line, eol - line) : std::string(line);
		GamepadMapping m;
		if (ParseMappingLine(s.c_str(), m))
			g_mappings.push_back(m);
		if (!eol)
			break;
		line = eol + 1;
	}
}

static void LoadGameControllerDB()
{
	if (g_dbLoaded)
		return;
	g_dbLoaded = true;

	g_mappings.clear();
	AddBuiltinPlayStationMappings();

	FILE *f = fopen("gamecontrollerdb.txt", "rb");
	if (f) {
		fseek(f, 0, SEEK_END);
		long fsize = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (fsize > 0 && fsize < 16 * 1024 * 1024) {
			std::vector<char> buf((size_t)fsize + 1, '\0');
			if (fread(buf.data(), 1, (size_t)fsize, f) == (size_t)fsize)
				LoadMappingsFromBuffer(buf.data());
		}
		fclose(f);
	}

	const char *envConfig = getenv("SDL_GAMECONTROLLERCONFIG");
	if (envConfig && *envConfig)
		LoadMappingsFromBuffer(envConfig);
}

static bool LookupMapping(uint16 vid, uint16 pid, GamepadMapping &out)
{
	// Search backwards so gamecontrollerdb.txt / SDL_GAMECONTROLLERCONFIG override built-ins
	for (int i = (int)g_mappings.size() - 1; i >= 0; --i) {
		if (g_mappings[i].vid == vid && g_mappings[i].pid == pid) {
			out = g_mappings[i];
			return true;
		}
	}
	return false;
}

static void QueryRawHidDevices(std::vector<HidDeviceEntry> &outDevices)
{
	outDevices.clear();

	UINT numDevices = 0;
	if (GetRawInputDeviceList(nullptr, &numDevices, sizeof(RAWINPUTDEVICELIST)) != 0 || numDevices == 0)
		return;

	std::vector<RAWINPUTDEVICELIST> list(numDevices);
	if (GetRawInputDeviceList(list.data(), &numDevices, sizeof(RAWINPUTDEVICELIST)) == (UINT)-1)
		return;

	for (UINT i = 0; i < numDevices; ++i) {
		if (list[i].dwType != RIM_TYPEHID)
			continue;

		HidDeviceEntry entry;
		memset(&entry, 0, sizeof(entry));

		UINT nameSize = sizeof(entry.path);
		if (GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICENAME, entry.path, &nameSize) == (UINT)-1)
			continue;
		entry.path[sizeof(entry.path) - 1] = '\0';

		entry.isXInput = ContainsCaseInsensitive(entry.path, "IG_");

		RID_DEVICE_INFO info;
		memset(&info, 0, sizeof(info));
		info.cbSize = sizeof(info);
		UINT infoSize = sizeof(info);
		if (GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICEINFO, &info, &infoSize) != (UINT)-1 &&
			info.dwType == RIM_TYPEHID) {
			entry.vid = (uint16)info.hid.dwVendorId;
			entry.pid = (uint16)info.hid.dwProductId;
		} else {
			ParseHex4AfterTag(entry.path, "VID_", entry.vid);
			ParseHex4AfterTag(entry.path, "PID_", entry.pid);
		}

		outDevices.push_back(entry);
	}
}

static bool IsXInputVidPid(const std::vector<HidDeviceEntry> &hidDevices, uint16 vid, uint16 pid)
{
	for (size_t i = 0; i < hidDevices.size(); ++i) {
		if (hidDevices[i].isXInput && hidDevices[i].vid == vid && hidDevices[i].pid == pid)
			return true;
	}
	return false;
}

static bool IsSonyDS4(uint16 vid, uint16 pid)
{
	return vid == 0x054C && (pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0);
}

static bool IsSonyDualSense(uint16 vid, uint16 pid)
{
	return vid == 0x054C && (pid == 0x0CE6 || pid == 0x0DF2);
}

static void CloseHidRumble(DInputPad &pad)
{
	if (pad.hidHandle != INVALID_HANDLE_VALUE) {
		if (pad.hidWritePending) {
			CancelIo(pad.hidHandle);
			pad.hidWritePending = false;
		}
		CloseHandle(pad.hidHandle);
		pad.hidHandle = INVALID_HANDLE_VALUE;
	}
	if (pad.hidOverlapped.hEvent) {
		CloseHandle(pad.hidOverlapped.hEvent);
		pad.hidOverlapped.hEvent = nullptr;
	}
	pad.rumbleType = RUMBLE_NONE;
	pad.lastMotor = 0;
}

static void SendHidRumble(DInputPad &pad, uint8 motor)
{
	if (pad.hidHandle == INVALID_HANDLE_VALUE || pad.rumbleType == RUMBLE_NONE)
		return;

	if (pad.hidWritePending) {
		if (!HasOverlappedIoCompleted(&pad.hidOverlapped)) {
			if (motor == 0) {
				CancelIo(pad.hidHandle);
			} else {
				return;
			}
		}
		pad.hidWritePending = false;
	}

	if (pad.hidOverlapped.hEvent)
		ResetEvent(pad.hidOverlapped.hEvent);

	BYTE report[48];
	memset(report, 0, sizeof(report));
	DWORD reportLen = 0;

	if (pad.rumbleType == RUMBLE_DS4_USB) {
		report[0] = 0x05;
		report[1] = 0x01; // rumble motors only; preserve LED lightbar
		report[4] = motor; // right (weak)
		report[5] = motor; // left (strong)
		reportLen = 32;
	} else if (pad.rumbleType == RUMBLE_DUALSENSE_USB) {
		report[0] = 0x02;
		report[1] = 0x03; // valid_flag0: compatible vibration + haptics select
		report[2] = 0x00; // valid_flag1: preserve LEDs & adaptive triggers
		report[3] = motor; // right (weak)
		report[4] = motor; // left (strong)
		reportLen = 48;
	}

	if (reportLen > 0) {
		DWORD written = 0;
		BOOL ok = WriteFile(pad.hidHandle, report, reportLen, &written, &pad.hidOverlapped);
		if (!ok && GetLastError() == ERROR_IO_PENDING)
			pad.hidWritePending = true;
		pad.lastMotor = motor;
		pad.lastRumbleTick = GetTickCount();
	}
}

static void TryOpenHidRumble(DInputPad &pad, const std::vector<HidDeviceEntry> &hidDevices)
{
	CloseHidRumble(pad);

	bool ds4 = IsSonyDS4(pad.vid, pad.pid);
	bool ds5 = IsSonyDualSense(pad.vid, pad.pid);
	if (!ds4 && !ds5)
		return;

	for (size_t i = 0; i < hidDevices.size(); ++i) {
		if (hidDevices[i].isXInput || hidDevices[i].vid != pad.vid || hidDevices[i].pid != pad.pid)
			continue;

		HANDLE h = CreateFileA(
			hidDevices[i].path,
			GENERIC_READ | GENERIC_WRITE,
			FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr,
			OPEN_EXISTING,
			FILE_FLAG_OVERLAPPED,
			nullptr);
		if (h == INVALID_HANDLE_VALUE)
			continue;

		PHIDP_PREPARSED_DATA preparsed = nullptr;
		HidRumbleType foundType = RUMBLE_NONE;
		if (HidD_GetPreparsedData(h, &preparsed)) {
			HIDP_CAPS caps;
			if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS) {
				// UsagePage 0x01 (Generic Desktop), Usage 0x04/0x05 (Joystick/Gamepad)
				if (caps.UsagePage == 0x01 && (caps.Usage == 0x04 || caps.Usage == 0x05)) {
					if (ds4 && caps.OutputReportByteLength == 32)
						foundType = RUMBLE_DS4_USB;
					else if (ds5 && caps.OutputReportByteLength == 48)
						foundType = RUMBLE_DUALSENSE_USB;
				}
			}
			HidD_FreePreparsedData(preparsed);
		}

		if (foundType != RUMBLE_NONE) {
			pad.hidHandle = h;
			pad.hidOverlapped.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
			pad.rumbleType = foundType;
			pad.lastMotor = 0;
			return;
		}

		CloseHandle(h);
	}
}

static void CancelPendingHidWrite(DInputPad &pad)
{
	if (pad.hidHandle != INVALID_HANDLE_VALUE && pad.hidWritePending) {
		CancelIo(pad.hidHandle);
		pad.hidWritePending = false;
	}
}

static void SwapPadsSafe(DInputPad &a, DInputPad &b)
{
	CancelPendingHidWrite(a);
	CancelPendingHidWrite(b);
	std::swap(a, b);
}

static void ReleasePad(DInputPad &pad)
{
	if (pad.lastMotor != 0) {
		SendHidRumble(pad, 0);
		if (pad.hidWritePending && pad.hidOverlapped.hEvent)
			WaitForSingleObject(pad.hidOverlapped.hEvent, 50);
	}
	CloseHidRumble(pad);

	if (pad.device) {
		pad.device->Unacquire();
		pad.device->Release();
		pad.device = nullptr;
	}
	pad = DInputPad();
}

struct AxisEnumContext {
	DInputPad *pad;
	int sliderCount;
};

static BOOL CALLBACK EnumAxisObjectsCallback(const DIDEVICEOBJECTINSTANCEA *obj, VOID *context)
{
	AxisEnumContext *ctx = (AxisEnumContext *)context;
	DInputPad *pad = ctx->pad;

	if (pad->numAxes >= MAX_DINPUT_AXES)
		return DIENUM_STOP;

	// Map by guidType to the actual DIJOYSTATE2 struct offset (obj->dwOfs is the
	// device-native HID offset, NOT the c_dfDIJoystick2 struct offset!).
	DWORD stateOfs = (DWORD)-1;
	if (IsEqualGUID(obj->guidType, GUID_XAxis))
		stateOfs = DIJOFS_X;
	else if (IsEqualGUID(obj->guidType, GUID_YAxis))
		stateOfs = DIJOFS_Y;
	else if (IsEqualGUID(obj->guidType, GUID_ZAxis))
		stateOfs = DIJOFS_Z;
	else if (IsEqualGUID(obj->guidType, GUID_RxAxis))
		stateOfs = DIJOFS_RX;
	else if (IsEqualGUID(obj->guidType, GUID_RyAxis))
		stateOfs = DIJOFS_RY;
	else if (IsEqualGUID(obj->guidType, GUID_RzAxis))
		stateOfs = DIJOFS_RZ;
	else if (IsEqualGUID(obj->guidType, GUID_Slider)) {
		if (ctx->sliderCount < 2)
			stateOfs = DIJOFS_SLIDER(ctx->sliderCount++);
	}

	if (stateOfs == (DWORD)-1)
		return DIENUM_CONTINUE;

	DIPROPRANGE range;
	range.diph.dwSize = sizeof(DIPROPRANGE);
	range.diph.dwHeaderSize = sizeof(DIPROPHEADER);
	range.diph.dwHow = DIPH_BYID;
	range.diph.dwObj = obj->dwType;
	range.lMin = -32767;
	range.lMax = 32767;
	pad->device->SetProperty(DIPROP_RANGE, &range.diph);

	// Avoid duplicate offsets
	for (int i = 0; i < pad->numAxes; ++i) {
		if (pad->axisOfs[i] == stateOfs)
			return DIENUM_CONTINUE;
	}

	pad->axisOfs[pad->numAxes++] = stateOfs;
	return DIENUM_CONTINUE;
}

struct DeviceEnumContext {
	const std::vector<HidDeviceEntry> *hidDevices;
	DInputPad newPads[MAX_DINPUT_PADS];
	int newCount;
};

static BOOL CALLBACK EnumGamepadsCallback(const DIDEVICEINSTANCEA *inst, VOID *context)
{
	DeviceEnumContext *ctx = (DeviceEnumContext *)context;
	if (ctx->newCount >= MAX_DINPUT_PADS)
		return DIENUM_STOP;

	uint16 vid = LOWORD(inst->guidProduct.Data1);
	uint16 pid = HIWORD(inst->guidProduct.Data1);

	// Skip XInput devices (Xbox controllers, Steam Input / DS4Windows virtual XInput pads)
	if (IsXInputVidPid(*ctx->hidDevices, vid, pid))
		return DIENUM_CONTINUE;

	GamepadMapping mapping;
	if (!LookupMapping(vid, pid, mapping))
		return DIENUM_CONTINUE;

	LPDIRECTINPUTDEVICE8 dev = nullptr;
	if (FAILED(g_dinput->CreateDevice(inst->guidInstance, &dev, nullptr)) || !dev)
		return DIENUM_CONTINUE;

	if (FAILED(dev->SetDataFormat(&c_dfDIJoystick2))) {
		dev->Release();
		return DIENUM_CONTINUE;
	}

	if (FAILED(dev->SetCooperativeLevel(g_hwnd, DISCL_NONEXCLUSIVE | DISCL_FOREGROUND))) {
		dev->Release();
		return DIENUM_CONTINUE;
	}

	// Disable DirectInput internal deadzone so CPad::StickFromAxes handles deadzones cleanly
	DIPROPDWORD dz;
	dz.diph.dwSize = sizeof(DIPROPDWORD);
	dz.diph.dwHeaderSize = sizeof(DIPROPHEADER);
	dz.diph.dwObj = 0;
	dz.diph.dwHow = DIPH_DEVICE;
	dz.dwData = 0;
	dev->SetProperty(DIPROP_DEADZONE, &dz.diph);

	DInputPad &pad = ctx->newPads[ctx->newCount];
	pad.device = dev;
	pad.instanceGuid = inst->guidInstance;
	pad.vid = vid;
	pad.pid = pid;
	pad.mapping = mapping;
	pad.hasMapping = true;
	pad.isSonyPlayStation = IsSonyDS4(vid, pid) || IsSonyDualSense(vid, pid);

	if (mapping.name[0]) {
		strncpy(pad.name, mapping.name, sizeof(pad.name) - 1);
		pad.name[sizeof(pad.name) - 1] = '\0';
	} else {
		strncpy(pad.name, inst->tszProductName, sizeof(pad.name) - 1);
		pad.name[sizeof(pad.name) - 1] = '\0';
	}

	AxisEnumContext axisCtx;
	axisCtx.pad = &pad;
	axisCtx.sliderCount = 0;
	dev->EnumObjects(EnumAxisObjectsCallback, &axisCtx, DIDFT_AXIS);

	// Sort axes by ascending DIJOYSTATE2 offset to match SDL/GLFW axis numbering (a0..aN)
	std::sort(pad.axisOfs, pad.axisOfs + pad.numAxes);

	TryOpenHidRumble(pad, *ctx->hidDevices);
	dev->Acquire();

	ctx->newCount++;
	return DIENUM_CONTINUE;
}

static void ReEnumerateDevices()
{
	if (!g_dinput || !g_hwnd)
		return;

	g_needReEnum = false;

	// Remember currently selected primary controller GUID so hotplug doesn't shuffle it
	GUID prevPrimaryGuid;
	bool hadPrimary = (g_numPads > 0 && g_pads[0].device != nullptr);
	if (hadPrimary)
		prevPrimaryGuid = g_pads[0].instanceGuid;

	for (int i = 0; i < g_numPads; ++i)
		ReleasePad(g_pads[i]);
	g_numPads = 0;

	std::vector<HidDeviceEntry> hidDevices;
	QueryRawHidDevices(hidDevices);

	DeviceEnumContext ctx;
	ctx.hidDevices = &hidDevices;
	ctx.newCount = 0;

	g_dinput->EnumDevices(DI8DEVCLASS_GAMECTRL, EnumGamepadsCallback, &ctx, DIEDFL_ATTACHEDONLY);

	for (int i = 0; i < ctx.newCount; ++i)
		g_pads[i] = ctx.newPads[i];
	g_numPads = ctx.newCount;

	// Restore previous primary controller to slot 0 if still attached
	if (hadPrimary) {
		for (int i = 1; i < g_numPads; ++i) {
			if (IsEqualGUID(g_pads[i].instanceGuid, prevPrimaryGuid)) {
				std::swap(g_pads[0], g_pads[i]);
				break;
			}
		}
	}
}

static int PovToHatMask(DWORD pov)
{
	if (LOWORD(pov) == 0xFFFF)
		return 0;

	int angle = (int)(pov % 36000);
	int mask = 0;
	if (angle >= 31500 || angle <= 4500) mask |= 1; // Up
	if (angle >= 4500  && angle <= 13500) mask |= 2; // Right
	if (angle >= 13500 && angle <= 22500) mask |= 4; // Down
	if (angle >= 22500 && angle <= 31500) mask |= 8; // Left
	return mask;
}

static LONG ReadRawAxis(const DInputPad &pad, const DIJOYSTATE2 &js, int axisIdx)
{
	if (axisIdx < 0 || axisIdx >= pad.numAxes)
		return 0;
	return *(const LONG *)((const BYTE *)&js + pad.axisOfs[axisIdx]);
}

static float NormalizeAxis(LONG raw)
{
	float v = (float)raw / 32767.0f;
	if (v < -1.0f) return -1.0f;
	if (v > 1.0f) return 1.0f;
	return v;
}

static bool EvalButton(const DInputPad &pad, const DIJOYSTATE2 &js, const InputBind &bind)
{
	if (bind.type == BIND_BUTTON) {
		return bind.index >= 0 && bind.index < 128 && (js.rgbButtons[bind.index] & 0x80) != 0;
	}
	if (bind.type == BIND_HAT) {
		if (bind.index < 0 || bind.index >= 4)
			return false;
		return (PovToHatMask(js.rgdwPOV[bind.index]) & bind.hatMask) != 0;
	}
	if (bind.type == BIND_AXIS) {
		float v = NormalizeAxis(ReadRawAxis(pad, js, bind.index));
		if (bind.invert) v = -v;
		if (bind.axisSign > 0) return v > 0.5f;
		if (bind.axisSign < 0) return v < -0.5f;
		return v > 0.0f;
	}
	return false;
}

static float EvalStickAxis(const DInputPad &pad, const DIJOYSTATE2 &js, const InputBind &bind)
{
	if (bind.type != BIND_AXIS)
		return 0.0f;

	float v = NormalizeAxis(ReadRawAxis(pad, js, bind.index));
	if (bind.axisSign > 0)
		v = v > 0.0f ? v : 0.0f;
	else if (bind.axisSign < 0)
		v = v < 0.0f ? -v : 0.0f;
	if (bind.invert)
		v = -v;
	return v;
}

static float EvalTrigger(const DInputPad &pad, const DIJOYSTATE2 &js, const InputBind &bind, bool &seenNonZero, int sonyFallbackBtn)
{
	if (bind.type == BIND_BUTTON) {
		return (bind.index >= 0 && bind.index < 128 && (js.rgbButtons[bind.index] & 0x80) != 0) ? 1.0f : 0.0f;
	}
	if (bind.type == BIND_HAT) {
		if (bind.index < 0 || bind.index >= 4)
			return 0.0f;
		return (PovToHatMask(js.rgdwPOV[bind.index]) & bind.hatMask) != 0 ? 1.0f : 0.0f;
	}
	if (bind.type == BIND_AXIS) {
		LONG raw = ReadRawAxis(pad, js, bind.index);
		if (!seenNonZero) {
			if (raw == 0) {
				// Fallback to digital L2/R2 button on Sony controllers if an unusual driver
				// does not report analog trigger axes
				if (pad.isSonyPlayStation && sonyFallbackBtn >= 0 && sonyFallbackBtn < 128 &&
					(js.rgbButtons[sonyFallbackBtn] & 0x80) != 0) {
					return 1.0f;
				}
				return 0.0f;
			}
			seenNonZero = true;
		}

		float v = NormalizeAxis(raw);
		float t = 0.0f;
		if (bind.axisSign > 0) {
			t = v > 0.0f ? v : 0.0f;
		} else if (bind.axisSign < 0) {
			t = v < 0.0f ? -v : 0.0f;
		} else {
			t = bind.invert ? (1.0f - v) * 0.5f : (v + 1.0f) * 0.5f;
		}
		if (t < 0.0f) t = 0.0f;
		if (t > 1.0f) t = 1.0f;
		return t;
	}
	return 0.0f;
}

static bool PollDevice(DInputPad &pad, DIJOYSTATE2 &js)
{
	if (!pad.device)
		return false;

	HRESULT hr = pad.device->Poll();
	if (FAILED(hr)) {
		hr = pad.device->Acquire();
		while (hr == DIERR_INPUTLOST)
			hr = pad.device->Acquire();

		if (hr == DIERR_UNPLUGGED || hr == DIERR_NOTFOUND || hr == E_HANDLE) {
			g_needReEnum = true;
			g_lastDeviceChangeTick = GetTickCount();
			return false;
		}
		if (FAILED(hr))
			return false;

		hr = pad.device->Poll();
		if (FAILED(hr)) {
			if (hr == DIERR_UNPLUGGED || hr == DIERR_NOTFOUND) {
				g_needReEnum = true;
				g_lastDeviceChangeTick = GetTickCount();
			}
			return false;
		}
	}

	memset(&js, 0, sizeof(js));
	hr = pad.device->GetDeviceState(sizeof(DIJOYSTATE2), &js);
	if (FAILED(hr)) {
		if (hr == DIERR_UNPLUGGED || hr == DIERR_NOTFOUND) {
			g_needReEnum = true;
			g_lastDeviceChangeTick = GetTickCount();
		}
		return false;
	}

	return true;
}

static CStandardPadState ReadStandardPad(DInputPad &pad, const DIJOYSTATE2 &js)
{
	const GamepadMapping &m = pad.mapping;
	CStandardPadState s;
	s.A = EvalButton(pad, js, m.a);
	s.B = EvalButton(pad, js, m.b);
	s.X = EvalButton(pad, js, m.x);
	s.Y = EvalButton(pad, js, m.y);
	s.LeftBumper = EvalButton(pad, js, m.leftShoulder);
	s.RightBumper = EvalButton(pad, js, m.rightShoulder);
	// Let PlayStation touchpad click also act as Select/Back alongside Share/Create
	s.Back = EvalButton(pad, js, m.back) || EvalButton(pad, js, m.touchpad);
	s.Start = EvalButton(pad, js, m.start);
	s.LeftThumb = EvalButton(pad, js, m.leftStick);
	s.RightThumb = EvalButton(pad, js, m.rightStick);
	s.DPadUp = EvalButton(pad, js, m.dpadUp);
	s.DPadDown = EvalButton(pad, js, m.dpadDown);
	s.DPadLeft = EvalButton(pad, js, m.dpadLeft);
	s.DPadRight = EvalButton(pad, js, m.dpadRight);
	s.LeftTrigger = EvalTrigger(pad, js, m.leftTrigger, pad.seenLeftTrigger, 6);
	s.RightTrigger = EvalTrigger(pad, js, m.rightTrigger, pad.seenRightTrigger, 7);
	s.LeftX = EvalStickAxis(pad, js, m.leftX);
	s.LeftY = EvalStickAxis(pad, js, m.leftY);
	s.RightX = EvalStickAxis(pad, js, m.rightX);
	s.RightY = EvalStickAxis(pad, js, m.rightY);
	return s;
}

static bool HasAnyStandardInput(const CStandardPadState &s)
{
	if (s.A || s.B || s.X || s.Y ||
		s.LeftBumper || s.RightBumper ||
		s.Back || s.Start ||
		s.LeftThumb || s.RightThumb ||
		s.DPadUp || s.DPadDown || s.DPadLeft || s.DPadRight)
		return true;
	if (s.LeftTrigger > 0.15f || s.RightTrigger > 0.15f)
		return true;
	return false;
}

} // namespace

void WinGamepad_Init(void *dinput8, void *hwnd)
{
	g_dinput = (LPDIRECTINPUT8)dinput8;
	g_hwnd = (HWND)hwnd;
	LoadGameControllerDB();
	ReEnumerateDevices();
}

void WinGamepad_Shutdown(void)
{
	for (int i = 0; i < g_numPads; ++i)
		ReleasePad(g_pads[i]);
	g_numPads = 0;
	g_dinput = nullptr;
	g_hwnd = nullptr;
}

void WinGamepad_OnDeviceChange(void)
{
	g_needReEnum = true;
	g_lastDeviceChangeTick = GetTickCount();
}

bool WinGamepad_UpdatePad(int padIndex, CPad *pad, bool handleShake)
{
	if (!pad || padIndex < 0)
		return false;

	if (g_needReEnum && (GetTickCount() - g_lastDeviceChangeTick) >= 200)
		ReEnumerateDevices();

	if (padIndex >= g_numPads)
		return false;

	DInputPad &diPad = g_pads[padIndex];
	DIJOYSTATE2 js;
	if (!PollDevice(diPad, js))
		return false;

	CStandardPadState standard = ReadStandardPad(diPad, js);
	pad->AffectFromStandardPad(standard);
	bool hasInput = pad->PCTempJoyState.CheckForInput();

	// If multiple non-XInput DirectInput pads are connected and slot 0 is idle,
	// auto-promote whichever other mapped pad the player presses.
	if (padIndex == 0 && !hasInput && g_numPads > 1) {
		for (int i = 1; i < g_numPads; ++i) {
			DIJOYSTATE2 altJs;
			if (!PollDevice(g_pads[i], altJs))
				continue;
			CStandardPadState altStd = ReadStandardPad(g_pads[i], altJs);
			if (HasAnyStandardInput(altStd)) {
				SwapPadsSafe(g_pads[0], g_pads[i]);
				pad->AffectFromStandardPad(altStd);
				hasInput = pad->PCTempJoyState.CheckForInput();
				break;
			}
		}
	}

	DInputPad &activePad = g_pads[padIndex];
	if (handleShake) {
		uint8 motor = 0;
		if (pad->ShakeDur > 0 && CMenuManager::m_PrefsUseVibration) {
			motor = pad->ShakeFreq;
			int32 stepMs = (int32)CTimer::GetTimeStepInMilliseconds();
			if (pad->ShakeDur < stepMs)
				pad->ShakeDur = 0;
			else
				pad->ShakeDur -= (int16)stepMs;
			if (pad->ShakeDur == 0)
				pad->ShakeFreq = 0;
		}

		if (activePad.rumbleType != RUMBLE_NONE) {
			DWORD now = GetTickCount();
			if (motor != activePad.lastMotor || (motor > 0 && (now - activePad.lastRumbleTick) >= 1000))
				SendHidRumble(activePad, motor);
		}
	}

	return hasInput;
}

void WinGamepad_StopShake(int padIndex)
{
	if (padIndex >= 0 && padIndex < g_numPads) {
		if (g_pads[padIndex].lastMotor != 0)
			SendHidRumble(g_pads[padIndex], 0);
	}
}

const char *WinGamepad_DetectActive(void)
{
	if (g_needReEnum)
		ReEnumerateDevices();

	for (int i = 0; i < g_numPads; ++i) {
		DIJOYSTATE2 js;
		if (!PollDevice(g_pads[i], js))
			continue;

		CStandardPadState s = ReadStandardPad(g_pads[i], js);
		if (HasAnyStandardInput(s)) {
			if (i != 0)
				SwapPadsSafe(g_pads[0], g_pads[i]);
			return g_pads[0].name;
		}
	}
	return nullptr;
}

const char *WinGamepad_GetName(int padIndex)
{
	if (padIndex >= 0 && padIndex < g_numPads && g_pads[padIndex].device != nullptr)
		return g_pads[padIndex].name;
	return nullptr;
}

#endif
