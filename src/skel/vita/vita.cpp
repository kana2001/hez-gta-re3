#ifdef PSP2

#include <psp2/ctrl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/touch.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "rwcore.h"
#include "skeleton.h"
#include "platform.h"
#include "crossplatform.h"

#include "main.h"
#include "FileMgr.h"
#include "Text.h"
#include "Pad.h"
#include "Timer.h"
#include "DMAudio.h"
#include "ControllerConfig.h"
#include "Frontend.h"
#include "IntroMovie.h"
#include "Game.h"
#include "PCSave.h"
#include "MemoryCard.h"
#include "Sprite2d.h"
#include "AnimViewer.h"
#include "Font.h"
#include "MemoryMgr.h"

// Reserve 256 MB user heap (ATTRIBUTE2=12 extended memory mode provides ~330 MB user RAM + 128 MB VRAM)
int _newlib_heap_size_user = 256 * 1024 * 1024;

long _dwOperatingSystemVersion = OS_WINXP;
size_t _dwMemAvailPhys = 256 * 1024 * 1024;
RwUInt32 gGameState;

rw::EngineOpenParams openParams;

static RwBool ForegroundApp = TRUE;
static RwBool RwInitialised = FALSE;
static RwInt32 GcurSel = 0, GcurSelVM = 0;
static RwBool useDefault = FALSE;
static psGlobalType PsGlobal;

#ifdef DETECT_JOYSTICK_MENU
char gSelectedJoystickName[128] = "PS Vita";
#endif

// Cached button/axis buffers for glfw-compatible query stubs
static unsigned char gButtons[GLFW_GAMEPAD_BUTTON_LAST + 1];
static float gAxes[GLFW_GAMEPAD_AXIS_LAST + 1];
static bool gHasExt2 = false;

static void PollVitaPadState(SceCtrlData &pad, SceTouchData &frontTouch, SceTouchData &backTouch)
{
	memset(&pad, 0, sizeof(pad));
	memset(&frontTouch, 0, sizeof(frontTouch));
	memset(&backTouch, 0, sizeof(backTouch));

	if (gHasExt2) {
		if (sceCtrlPeekBufferPositiveExt2(0, &pad, 1) < 0)
			sceCtrlPeekBufferPositive(0, &pad, 1);
	} else {
		sceCtrlPeekBufferPositive(0, &pad, 1);
	}

	sceTouchPeek(SCE_TOUCH_PORT_FRONT, &frontTouch, 1);
	sceTouchPeek(SCE_TOUCH_PORT_BACK, &backTouch, 1);
}

static void EvalVitaTouchVirtualButtons(const SceTouchData &backTouch, bool &l2, bool &r2, bool &l3, bool &r3)
{
	// Back touchpad native range: x in [0, 1919], y in [108, 889] on Vita 2000
	// Use inner-safe quadrants with slight center margin to reduce accidental palm touches
	for (uint32 i = 0; i < backTouch.reportNum; i++) {
		int x = backTouch.report[i].x;
		int y = backTouch.report[i].y;
		if (y < 500) {
			if (x < 900)
				l2 = true;
			else if (x > 1020)
				r2 = true;
		} else {
			if (x < 900)
				l3 = true;
			else if (x > 1020)
				r3 = true;
		}
	}
}

static void FillGlfwStateFromVita(const SceCtrlData &pad, const SceTouchData &backTouch)
{
	bool l2 = (pad.buttons & SCE_CTRL_L2) != 0 || pad.lt > 32;
	bool r2 = (pad.buttons & SCE_CTRL_R2) != 0 || pad.rt > 32;
	bool l3 = (pad.buttons & SCE_CTRL_L3) != 0;
	bool r3 = (pad.buttons & SCE_CTRL_R3) != 0;
	EvalVitaTouchVirtualButtons(backTouch, l2, r2, l3, r3);

	gButtons[GLFW_GAMEPAD_BUTTON_CROSS]        = (pad.buttons & SCE_CTRL_CROSS)    ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_CIRCLE]       = (pad.buttons & SCE_CTRL_CIRCLE)   ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_SQUARE]       = (pad.buttons & SCE_CTRL_SQUARE)   ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_TRIANGLE]     = (pad.buttons & SCE_CTRL_TRIANGLE) ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_LEFT_BUMPER]  = (pad.buttons & SCE_CTRL_L1)       ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER] = (pad.buttons & SCE_CTRL_R1)       ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_BACK]         = (pad.buttons & SCE_CTRL_SELECT)   ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_START]        = (pad.buttons & SCE_CTRL_START)    ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_GUIDE]        = GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_LEFT_THUMB]   = l3 ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_RIGHT_THUMB]  = r3 ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_DPAD_UP]      = (pad.buttons & SCE_CTRL_UP)       ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT]   = (pad.buttons & SCE_CTRL_RIGHT)    ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN]    = (pad.buttons & SCE_CTRL_DOWN)     ? GLFW_PRESS : GLFW_RELEASE;
	gButtons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT]    = (pad.buttons & SCE_CTRL_LEFT)     ? GLFW_PRESS : GLFW_RELEASE;

	gAxes[GLFW_GAMEPAD_AXIS_LEFT_X]        = ((float)pad.lx - 128.0f) / 128.0f;
	gAxes[GLFW_GAMEPAD_AXIS_LEFT_Y]        = ((float)pad.ly - 128.0f) / 128.0f;
	gAxes[GLFW_GAMEPAD_AXIS_RIGHT_X]       = ((float)pad.rx - 128.0f) / 128.0f;
	gAxes[GLFW_GAMEPAD_AXIS_RIGHT_Y]       = ((float)pad.ry - 128.0f) / 128.0f;
	gAxes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER]  = l2 ? 1.0f : -1.0f;
	gAxes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = r2 ? 1.0f : -1.0f;
}

extern "C" {

unsigned char* glfwGetJoystickButtons(int jid, int* count)
{
	SceCtrlData pad;
	SceTouchData frontTouch, backTouch;
	PollVitaPadState(pad, frontTouch, backTouch);
	FillGlfwStateFromVita(pad, backTouch);
	if (count)
		*count = GLFW_GAMEPAD_BUTTON_LAST + 1;
	return gButtons;
}

float* glfwGetJoystickAxes(int jid, int* count)
{
	SceCtrlData pad;
	SceTouchData frontTouch, backTouch;
	PollVitaPadState(pad, frontTouch, backTouch);
	FillGlfwStateFromVita(pad, backTouch);
	if (count)
		*count = GLFW_GAMEPAD_AXIS_LAST + 1;
	return gAxes;
}

int glfwGetGamepadState(int jid, GLFWgamepadstate* state)
{
	SceCtrlData pad;
	SceTouchData frontTouch, backTouch;
	PollVitaPadState(pad, frontTouch, backTouch);
	FillGlfwStateFromVita(pad, backTouch);
	memcpy(state->buttons, gButtons, sizeof(state->buttons));
	memcpy(state->axes, gAxes, sizeof(state->axes));
	return 1;
}

int glfwJoystickPresent(int jid)
{
	return jid == 0 ? 1 : 0;
}

int glfwJoystickIsGamepad(int jid)
{
	return jid == 0 ? 1 : 0;
}

const char* glfwGetJoystickName(int jid)
{
	return jid == 0 ? "PS Vita" : NULL;
}

} // extern "C"

void _psCreateFolder(const char *path)
{
	if (!path || !path[0])
		return;
	char full[512];
	if (strchr(path, ':') != NULL)
		snprintf(full, sizeof(full), "%s", path);
	else
		snprintf(full, sizeof(full), "ux0:data/gta3/%s", path);
	sceIoMkdir(full, 0777);
}

const char *_psGetUserFilesFolder()
{
	static char szUserFiles[256] = "ux0:data/gta3/userfiles";
	sceIoMkdir("ux0:data/gta3", 0777);
	sceIoMkdir(szUserFiles, 0777);
	return szUserFiles;
}

RwBool psCameraBeginUpdate(RwCamera *camera)
{
	if (!RwCameraBeginUpdate(Scene.camera)) {
		ForegroundApp = FALSE;
		RsEventHandler(rsACTIVATE, (void *)FALSE);
		return FALSE;
	}
	return TRUE;
}

void psCameraShowRaster(RwCamera *camera)
{
	if (CMenuManager::m_PrefsVsync)
		RwCameraShowRaster(camera, nullptr, rwRASTERFLIPWAITVSYNC);
	else
		RwCameraShowRaster(camera, nullptr, rwRASTERFLIPDONTWAIT);
}

RwImage *psGrabScreen(RwCamera *pCamera)
{
	rw::Image *image = RwCameraGetRaster(pCamera)->toImage();
	if (image) {
		image->removeMask();
		return image;
	}
	return nil;
}

double psTimer(void)
{
	return (double)sceKernelGetProcessTimeWide() / 1000.0;
}

void psMouseSetPos(RwV2d *pos)
{
	PSGLOBAL(lastMousePos.x) = (RwInt32)pos->x;
	PSGLOBAL(lastMousePos.y) = (RwInt32)pos->y;
}

RwMemoryFunctions* psGetMemoryFunctions(void)
{
#ifdef USE_CUSTOM_ALLOCATOR
	return &memFuncs;
#else
	return nil;
#endif
}

RwBool psInstallFileSystem(void)
{
	return TRUE;
}

RwBool psNativeTextureSupport(void)
{
	return TRUE;
}

void _InputTranslateShiftKeyUpDown(RsKeyCodes *rs)
{
	(void)rs;
}

void _InputInitialiseJoys()
{
	PSGLOBAL(joy1id) = 0;
	PSGLOBAL(joy2id) = -1;
	ControlsManager.InitDefaultControlConfigJoyPad(GLFW_GAMEPAD_BUTTON_LAST + 1);
}

long _InputInitialiseMouse()
{
	return 0;
}

void HandleExit()
{
}

void InitialiseLanguage()
{
	CGame::nastyGame = true;
	CMenuManager::m_PrefsAllowNastyGame = true;
	CGame::noProstitutes = false;
	CMenuManager::m_PrefsLanguage = CMenuManager::LANGUAGE_AMERICAN;
	CMenuManager::OS_Language = LANG_ENGLISH;
	TheText.Unload();
	TheText.Load();
}

RwBool psInitialize(void)
{
	PsGlobal.window = nullptr;
	PsGlobal.lastMousePos.x = PsGlobal.lastMousePos.y = 0.0f;
	PsGlobal.mouseWheel = 0.0;
	PsGlobal.fullScreen = TRUE;
	PsGlobal.cursorIsInWindow = FALSE;
	PsGlobal.joy1id = 0;
	PsGlobal.joy2id = -1;

	RsGlobal.ps = &PsGlobal;

	CFileMgr::Initialise();

	C_PcSave::SetSaveDirectory(_psGetUserFilesFolder());
	InitialiseLanguage();

	gGameState = GS_START_UP;
	_dwOperatingSystemVersion = OS_WINXP;

#if GTA_VERSION >= GTA3_PC_11
	FrontEndMenuManager.LoadSettings();
#endif

	TheText.Unload();
	return TRUE;
}

void psTerminate(void)
{
}

static RwChar **_VMList = nil;

RwInt32 _psGetNumVideModes()
{
	return 1;
}

static RwBool _psFreeVideoModeList()
{
	if (_VMList == nil)
		return TRUE;
	RwFree(_VMList[0]);
	RwFree(_VMList);
	_VMList = nil;
	return TRUE;
}

RwChar **_psGetVideoModeList()
{
	if (_VMList != nil)
		return _VMList;
	_VMList = (RwChar **)RwCalloc(1, sizeof(RwChar *));
	_VMList[0] = (RwChar *)RwCalloc(32, sizeof(RwChar));
	strcpy(_VMList[0], "960 X 544 X 32");
	return _VMList;
}

RwBool IsForegroundApp()
{
	return !!ForegroundApp;
}

RwBool psSelectDevice()
{
	GcurSel = 0;
	GcurSelVM = 0;

	RwEngineSetSubSystem(GcurSel);
	RwEngineSetVideoMode(GcurSelVM);

	FrontEndMenuManager.m_nPrefsWidth = 960;
	FrontEndMenuManager.m_nPrefsHeight = 544;
	FrontEndMenuManager.m_nPrefsDepth = 32;
	FrontEndMenuManager.m_nPrefsWindowed = 0;
	FrontEndMenuManager.m_nDisplayVideoMode = 0;
	FrontEndMenuManager.m_nPrefsVideoMode = 0;
	FrontEndMenuManager.m_nCurrOption = 0;

	RsGlobal.maximumWidth = 960;
	RsGlobal.maximumHeight = 544;
	RsGlobal.width = 960;
	RsGlobal.height = 544;
	PSGLOBAL(fullScreen) = TRUE;

	return TRUE;
}

static void psPostRWinit(void)
{
	_InputInitialiseJoys();
	_InputInitialiseMouse();
	CPad::GetPad(0)->Clear(true);
	CPad::GetPad(1)->Clear(true);
}

RwBool _psSetVideoMode(RwInt32 subSystem, RwInt32 videoMode)
{
	RwInitialised = FALSE;
	RsEventHandler(rsRWTERMINATE, nil);

	GcurSel = subSystem;
	GcurSelVM = videoMode;
	useDefault = TRUE;

	if (RsEventHandler(rsRWINITIALIZE, &openParams) == rsEVENTERROR)
		return FALSE;

	RwInitialised = TRUE;
	useDefault = FALSE;

	RwRect r = { 0, 0, RsGlobal.maximumWidth, RsGlobal.maximumHeight };
	RsEventHandler(rsCAMERASIZE, &r);
	psPostRWinit();
	return TRUE;
}

void _psSelectScreenVM(RwInt32 videoMode)
{
	RwTexDictionarySetCurrent(nil);
	FrontEndMenuManager.UnloadTextures();
	if (!_psSetVideoMode(0, videoMode))
		RsGlobal.quit = TRUE;
	else
		FrontEndMenuManager.LoadAllTextures();
}

static CStandardPadState StandardPadFromVita(const SceCtrlData &pad, const SceTouchData &backTouch)
{
	bool l2 = (pad.buttons & SCE_CTRL_L2) != 0 || pad.lt > 32;
	bool r2 = (pad.buttons & SCE_CTRL_R2) != 0 || pad.rt > 32;
	bool l3 = (pad.buttons & SCE_CTRL_L3) != 0;
	bool r3 = (pad.buttons & SCE_CTRL_R3) != 0;
	EvalVitaTouchVirtualButtons(backTouch, l2, r2, l3, r3);

	CStandardPadState standard;
	standard.A            = (pad.buttons & SCE_CTRL_CROSS)    != 0;
	standard.B            = (pad.buttons & SCE_CTRL_CIRCLE)   != 0;
	standard.X            = (pad.buttons & SCE_CTRL_SQUARE)   != 0;
	standard.Y            = (pad.buttons & SCE_CTRL_TRIANGLE) != 0;
	standard.LeftBumper   = (pad.buttons & SCE_CTRL_L1)       != 0;
	standard.RightBumper  = (pad.buttons & SCE_CTRL_R1)       != 0;
	standard.Back         = (pad.buttons & SCE_CTRL_SELECT)   != 0;
	standard.Start        = (pad.buttons & SCE_CTRL_START)    != 0;
	standard.LeftThumb    = l3;
	standard.RightThumb   = r3;
	standard.DPadUp       = (pad.buttons & SCE_CTRL_UP)       != 0;
	standard.DPadDown     = (pad.buttons & SCE_CTRL_DOWN)     != 0;
	standard.DPadLeft     = (pad.buttons & SCE_CTRL_LEFT)     != 0;
	standard.DPadRight    = (pad.buttons & SCE_CTRL_RIGHT)    != 0;
	standard.LeftTrigger  = (pad.lt > 32) ? ((float)pad.lt / 255.0f) : (l2 ? 1.0f : 0.0f);
	standard.RightTrigger = (pad.rt > 32) ? ((float)pad.rt / 255.0f) : (r2 ? 1.0f : 0.0f);
	standard.LeftX        = ((float)pad.lx - 128.0f) / 128.0f;
	standard.LeftY        = ((float)pad.ly - 128.0f) / 128.0f;
	standard.RightX       = ((float)pad.rx - 128.0f) / 128.0f;
	standard.RightY       = ((float)pad.ry - 128.0f) / 128.0f;
	return standard;
}

void CapturePad(RwInt32 padID)
{
	if (padID != 0)
		return;

	SceCtrlData padData;
	SceTouchData frontTouch, backTouch;
	PollVitaPadState(padData, frontTouch, backTouch);
	FillGlfwStateFromVita(padData, backTouch);

	if (ControlsManager.m_bFirstCapture == false)
		memcpy(&ControlsManager.m_OldState, &ControlsManager.m_NewState, sizeof(ControlsManager.m_NewState));

	ControlsManager.m_NewState.buttons = gButtons;
	ControlsManager.m_NewState.numButtons = GLFW_GAMEPAD_BUTTON_LAST + 1;
	ControlsManager.m_NewState.id = 0;
	ControlsManager.m_NewState.isGamepad = true;

	if (ControlsManager.m_bFirstCapture == true) {
		memcpy(&ControlsManager.m_OldState, &ControlsManager.m_NewState, sizeof(ControlsManager.m_NewState));
		ControlsManager.m_bFirstCapture = false;
	}

	CPad *pad = CPad::GetPad(CPad::m_bMapPadOneToPadTwo ? 1 : padID);
	pad->AffectFromStandardPad(StandardPadFromVita(padData, backTouch));
}

void joysChangeCB(int jid, int event)
{
	(void)jid;
	(void)event;
}

int main(int argc, char *argv[])
{
	sceIoMkdir("ux0:data/gta3", 0777);
	sceIoMkdir("ux0:data/gta3/userfiles", 0777);
	chdir("ux0:data/gta3");

	// Max Vita clocks for smooth GTA III framerate
	scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);

	if (sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE) >= 0) {
		gHasExt2 = true;
	} else {
		sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
		gHasExt2 = false;
	}
	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
	sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);

#ifdef USE_CUSTOM_ALLOCATOR
	InitMemoryMgr();
#endif

	if (RsEventHandler(rsINITIALIZE, nil) == rsEVENTERROR) {
		sceKernelExitProcess(1);
		return 1;
	}

	for (RwInt32 i = 1; i < argc; i++)
		RsEventHandler(rsPREINITCOMMANDLINE, argv[i]);

	openParams.width = 960;
	openParams.height = 544;
	openParams.windowtitle = RsGlobal.appName;

	ControlsManager.MakeControllerActionsBlank();
	ControlsManager.InitDefaultControlConfiguration();

	if (rsEVENTERROR == RsEventHandler(rsRWINITIALIZE, &openParams)) {
		RsEventHandler(rsTERMINATE, nil);
		sceKernelExitProcess(1);
		return 1;
	}

	psPostRWinit();

	for (RwInt32 i = 1; i < argc; i++)
		RsEventHandler(rsCOMMANDLINE, argv[i]);

	{
		RwRect r = { 0, 0, RsGlobal.maximumWidth, RsGlobal.maximumHeight };
		RsEventHandler(rsCAMERASIZE, &r);
	}

	{
		CFileMgr::SetDirMyDocuments();
#ifdef LOAD_INI_SETTINGS
		int connectedPadButtons = ControlsManager.ms_padButtonsInited;
#endif
		int32 gta3set = CFileMgr::OpenFile("gta3.set", "r");
		if (gta3set) {
			ControlsManager.LoadSettings(gta3set);
			CFileMgr::CloseFile(gta3set);
		}
		CFileMgr::SetDir("");
#ifdef LOAD_INI_SETTINGS
		LoadINIControllerSettings();
		if (connectedPadButtons != 0)
			ControlsManager.InitDefaultControlConfigJoyPad(connectedPadButtons);
		SaveINISettings();
		SaveINIControllerSettings();
#endif
	}

	while (TRUE) {
		RwInitialised = TRUE;

		RwV2d pos;
		pos.x = RsGlobal.maximumWidth * 0.5f;
		pos.y = RsGlobal.maximumHeight * 0.5f;
		RsMouseSetPos(&pos);

		while (!RsGlobal.quit && !FrontEndMenuManager.m_bWantToRestart) {
			if (ForegroundApp) {
				switch (gGameState) {
				case GS_START_UP:
					gGameState = GS_INIT_ONCE;
					break;

				case GS_INIT_LOGO_MPEG:
				case GS_LOGO_MPEG:
				case GS_INIT_INTRO_MPEG:
				case GS_INTRO_MPEG:
					gGameState = GS_INIT_ONCE;
					break;

				case GS_INIT_ONCE:
					LoadingScreen(nil, nil, "loadsc0");
					if (!CGame::InitialiseOnceAfterRW())
						RsGlobal.quit = TRUE;
					gGameState = GS_INIT_FRONTEND;
					break;

				case GS_INIT_FRONTEND:
					LoadingScreen(nil, nil, "loadsc0");
					FrontEndMenuManager.m_bGameNotLoaded = true;
					CMenuManager::m_bStartUpFrontEndRequested = true;
					FrontEndMenuManager.m_nPrefsVideoMode = GcurSelVM;
					FrontEndMenuManager.m_nDisplayVideoMode = GcurSelVM;
					gGameState = GS_FRONTEND;
					break;

				case GS_FRONTEND:
				{
					RsEventHandler(rsFRONTENDIDLE, nil);
					if (!FrontEndMenuManager.m_bMenuActive && !FrontEndMenuManager.m_bWantToLoad)
						gGameState = GS_INIT_PLAYING_GAME;
					if (FrontEndMenuManager.m_bWantToLoad) {
						InitialiseGame();
						FrontEndMenuManager.m_bGameNotLoaded = false;
						gGameState = GS_PLAYING_GAME;
					}
					break;
				}

				case GS_INIT_PLAYING_GAME:
					InitialiseGame();
					FrontEndMenuManager.m_bGameNotLoaded = false;
					gGameState = GS_PLAYING_GAME;
					break;

				case GS_PLAYING_GAME:
				{
					float ms = (float)CTimer::GetCurrentTimeInCycles() / (float)CTimer::GetCyclesPerMillisecond();
					if (RwInitialised) {
						int32 frameLimit = CMenuManager::GetFrameLimit();
						if (frameLimit == 0 || (frameLimit == LOGICAL_FRAME_RATE ? CTimer::IsLogicalFrameDue(ms) : (1000.0f / (float)frameLimit) < ms))
							RsEventHandler(rsIDLE, (void *)TRUE);
					}
					break;
				}
				}
			} else {
				if (RwCameraBeginUpdate(Scene.camera)) {
					RwCameraEndUpdate(Scene.camera);
					ForegroundApp = TRUE;
					RsEventHandler(rsACTIVATE, (void *)TRUE);
				}
			}
		}

		CIntroMovie::Close();
		RwInitialised = FALSE;

		if (!FrontEndMenuManager.m_bWantToRestart) {
			FrontEndMenuManager.UnloadTextures();
			break;
		}

		CPad::ResetCheats();
		CPad::StopPadsShaking();
		DMAudio.ChangeMusicMode(MUSICMODE_DISABLE);
		CTimer::Stop();

		if (FrontEndMenuManager.m_bWantToLoad) {
			CGame::ShutDownForRestart();
			CGame::InitialiseWhenRestarting();
			DMAudio.ChangeMusicMode(MUSICMODE_GAME);
			LoadSplash(GetLevelSplashScreen(CGame::currLevel));
			FrontEndMenuManager.m_bWantToLoad = false;
		} else {
			if (gGameState == GS_PLAYING_GAME)
				CGame::ShutDown();
			CTimer::Stop();
			if (FrontEndMenuManager.m_bFirstTime == true)
				gGameState = GS_INIT_FRONTEND;
			else
				gGameState = GS_INIT_PLAYING_GAME;
		}

		FrontEndMenuManager.m_bFirstTime = false;
		FrontEndMenuManager.m_bWantToRestart = false;
	}

	if (gGameState == GS_PLAYING_GAME)
		CGame::ShutDown();

	DMAudio.Terminate();
	_psFreeVideoModeList();
	RsEventHandler(rsRWTERMINATE, nil);
	RsEventHandler(rsTERMINATE, nil);

	sceKernelExitProcess(0);
	return 0;
}

#endif // PSP2
