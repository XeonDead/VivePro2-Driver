// Elevated Windows service helper for Vive Pro 2 driver on Windows.
// Applies and verifies GPU scheduling priority class REALTIME (5) and CPU
// HIGH_PRIORITY_CLASS on SteamVR's vrserver.exe and vrcompositor.exe (the host of
// lvr009), and at least GPU priority 4 (High) + CPU HIGH_PRIORITY_CLASS on all
// VR-related processes (vr*.exe, SteamVR*.exe, steamtours.exe); anything already
// at priority 5 keeps 5 (never downgraded). Also reads lvr009's active-game hint
// from Global\VP2GamePrioHintV1 and boosts the hinted scene game process to GPU
// priority 4 (High, below compositor 5; preserving 5) and CPU HIGH_PRIORITY_CLASS,
// restoring its original priorities when the hint clears, changes, or goes stale.
// Designed after HTC's ViveAgentService -> ViveVRCompositorHelper chain, with a
// local log of verified values and a single seqlock shared-memory hint input.

#include <windows.h>
#include <winsvc.h>
#include <tlhelp32.h>
#include <sddl.h>

#include "game_prio_hint.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <map>
#include <string>

namespace {

constexpr wchar_t kServiceName[] = L"VivePro2PriorityHelper";
constexpr wchar_t kServiceDisplay[] = L"Vive Pro 2 Priority Helper";
constexpr wchar_t kLogDir[] = L"C:\\ProgramData\\VivePro2-Driver";
constexpr wchar_t kLogPath[] = L"C:\\ProgramData\\VivePro2-Driver\\prio-helper.log";
constexpr DWORD kGpuPrioRealtime = 5;
constexpr DWORD kGpuPrioHigh = 4;
constexpr DWORD kCpuPrioHigh = HIGH_PRIORITY_CLASS;
constexpr DWORD kCpuPrioRealtime = REALTIME_PRIORITY_CLASS;
constexpr DWORD kGameGpuPrio = kGpuPrioHigh; // High, one step below compositor's Realtime (5)
constexpr DWORD kGameCpuPrio = HIGH_PRIORITY_CLASS;
constexpr unsigned long long kMaxLogBytes = 4ull * 1024ull * 1024ull;

using D3DKMTSetGpuPrioFn = long(__stdcall*)(HANDLE, DWORD);
using D3DKMTGetGpuPrioFn = long(__stdcall*)(HANDLE, DWORD*);

D3DKMTSetGpuPrioFn g_setGpuPrio = nullptr;
D3DKMTGetGpuPrioFn g_getGpuPrio = nullptr;
bool g_consoleMode = true;
HANDLE g_stopEvent = nullptr;
SERVICE_STATUS_HANDLE g_serviceHandle = nullptr;
SERVICE_STATUS g_serviceStatus{};

void init_d3dkmt() {
	static bool done = false;
	if (done) return;
	done = true;
	HMODULE gdi = LoadLibraryW(L"gdi32.dll");
	if (!gdi) return;
	g_setGpuPrio = reinterpret_cast<D3DKMTSetGpuPrioFn>(
		GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"));
	g_getGpuPrio = reinterpret_cast<D3DKMTGetGpuPrioFn>(
		GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass"));
}

void log_line(const wchar_t* fmt, ...) {
	wchar_t body[1024];
	va_list ap;
	va_start(ap, fmt);
	vswprintf_s(body, _countof(body), fmt, ap);
	va_end(ap);

	SYSTEMTIME st{};
	GetLocalTime(&st);
	wchar_t full[1200];
	swprintf_s(full, _countof(full), L"%04u-%02u-%02u %02u:%02u:%02u.%03u %ls\r\n",
		st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, body);

	if (g_consoleMode) {
		wprintf(L"%ls", full);
		fflush(stdout);
	}
	OutputDebugStringW(full);

	CreateDirectoryW(kLogDir, nullptr);
	HANDLE hf = CreateFileW(kLogPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
		OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE) return;
	LARGE_INTEGER sz{};
	if (GetFileSizeEx(hf, &sz) && static_cast<unsigned long long>(sz.QuadPart) > kMaxLogBytes) {
		SetFilePointer(hf, 0, nullptr, FILE_BEGIN);
		SetEndOfFile(hf);
	}
	char utf8[4800];
	int ulen = WideCharToMultiByte(CP_UTF8, 0, full, -1, utf8, sizeof(utf8), nullptr, nullptr);
	if (ulen > 1) {
		SetFilePointer(hf, 0, nullptr, FILE_END);
		DWORD written = 0;
		WriteFile(hf, utf8, static_cast<DWORD>(ulen - 1), &written, nullptr);
	}
	CloseHandle(hf);
}

bool enable_token_privilege(HANDLE hToken, const wchar_t* name, DWORD* outErr) {
	LUID luid{};
	if (!LookupPrivilegeValueW(nullptr, name, &luid)) {
		if (outErr) *outErr = GetLastError();
		return false;
	}
	TOKEN_PRIVILEGES tp{};
	tp.PrivilegeCount = 1;
	tp.Privileges[0].Luid = luid;
	tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
	SetLastError(ERROR_SUCCESS);
	if (!AdjustTokenPrivileges(hToken, FALSE, &tp, 0, nullptr, nullptr)) {
		if (outErr) *outErr = GetLastError();
		return false;
	}
	DWORD err = GetLastError();
	if (outErr) *outErr = err;
	return err == ERROR_SUCCESS;
}

struct ProcState {
	FILETIME createTime{};
	bool appliedLogged = false;
	bool gameBoosted = false;
	bool gameGpuBeforeValid = false;
	DWORD gameGpuBefore = 0;
	DWORD gameCpuBefore = 0;
	bool gameFailLogged = false;
};

HANDLE g_hintMap = nullptr;
vp2_prio_hint::SharedBlock* g_hintView = nullptr;

bool same_time(const FILETIME& a, const FILETIME& b);

bool is_excluded_game_basename(const wchar_t* name) {
	if (!name || !name[0]) return true;
	static const wchar_t* const kExcluded[] = {
		L"system", L"lsass.exe", L"csrss.exe", L"smss.exe", L"wininit.exe", L"winlogon.exe",
		L"services.exe", L"svchost.exe", L"explorer.exe", L"steam.exe",
		L"vrserver.exe", L"vrcompositor.exe", L"vrmonitor.exe", L"vrdashboard.exe",
		L"vrstartup.exe", L"vrwebhelper.exe", L"steamtours.exe", L"fpsvr.exe", L"openhouse-overlay.exe",
	};
	for (const wchar_t* x : kExcluded) {
		if (_wcsicmp(name, x) == 0) return true;
	}
	return false;
}

bool is_vr_process_target(const wchar_t* name, DWORD* outGpuTarget) {
	if (!name || !name[0]) return false;
	const size_t len = wcslen(name);
	if (len < 4 || _wcsicmp(name + len - 4, L".exe") != 0) return false;
	if (_wcsicmp(name, L"vrserver.exe") == 0 || _wcsicmp(name, L"vrcompositor.exe") == 0) {
		if (outGpuTarget) *outGpuTarget = kGpuPrioRealtime;
		return true;
	}
	if (_wcsnicmp(name, L"vr", 2) == 0 || _wcsnicmp(name, L"steamvr", 7) == 0 ||
		_wcsicmp(name, L"steamtours.exe") == 0) {
		if (outGpuTarget) *outGpuTarget = kGpuPrioHigh;
		return true;
	}
	return false;
}

bool path_is_under_dir_ci(const wchar_t* path, const wchar_t* dir) {
	if (!path || !dir) return false;
	const size_t n = wcslen(dir);
	if (n == 0) return false;
	if (_wcsnicmp(path, dir, n) != 0) return false;
	return dir[n - 1] == L'\\' || path[n] == L'\\' || path[n] == L'\0';
}

bool game_image_path_ok(HANDLE hProc, const wchar_t* expectedBase) {
	wchar_t path[1024] = {};
	DWORD sz = static_cast<DWORD>(_countof(path));
	if (!QueryFullProcessImageNameW(hProc, 0, path, &sz) || sz == 0) return false;
	if (path[1] != L':') return false;
	const wchar_t* base = wcsrchr(path, L'\\');
	base = base ? base + 1 : path;
	if (_wcsicmp(base, expectedBase) != 0) return false;
	wchar_t winDir[MAX_PATH] = {};
	UINT wn = GetWindowsDirectoryW(winDir, MAX_PATH);
	if (wn == 0 || wn >= MAX_PATH) return false;
	return !path_is_under_dir_ci(path, winDir);
}

bool create_hint_mapping_named(const wchar_t* name, HANDLE& outMap, vp2_prio_hint::SharedBlock*& outView) {
	outMap = nullptr;
	outView = nullptr;
	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = FALSE;
	PSECURITY_DESCRIPTOR sd = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
			L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;BU)", SDDL_REVISION_1, &sd, nullptr)) {
		return false;
	}
	sa.lpSecurityDescriptor = sd;
	HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0,
		static_cast<DWORD>(sizeof(vp2_prio_hint::SharedBlock)), name);
	const DWORD createErr = GetLastError();
	LocalFree(sd);
	if (!hMap) return false;
	auto* view = static_cast<vp2_prio_hint::SharedBlock*>(
		MapViewOfFile(hMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(vp2_prio_hint::SharedBlock)));
	if (!view) {
		CloseHandle(hMap);
		return false;
	}
	if (createErr != ERROR_ALREADY_EXISTS) {
		view->seq = 0;
		vp2_prio_hint::write_block(view, 0, GetTickCount64(), L"");
	}
	outMap = hMap;
	outView = view;
	return true;
}

bool init_service_hint_mapping() {
	if (g_hintView) return true;
	if (!create_hint_mapping_named(vp2_prio_hint::kMappingName, g_hintMap, g_hintView)) {
		log_line(L"hint mapping create failed %ls gle=%lu", vp2_prio_hint::kMappingName, GetLastError());
		return false;
	}
	return true;
}

uint32_t resolve_hint_target(HANDLE& outProc, const vp2_prio_hint::SharedBlock& h) {
	outProc = nullptr;
	if (h.pid == 0 || h.imageName[0] == L'\0') return 0;
	if (is_excluded_game_basename(h.imageName)) return 0;

	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) return 0;
	bool foundMatch = false;
	wchar_t liveBase[64] = {};
	PROCESSENTRY32W pe{};
	pe.dwSize = sizeof(pe);
	if (Process32FirstW(snap, &pe)) {
		do {
			if (pe.th32ProcessID == h.pid) {
				if (_wcsicmp(pe.szExeFile, h.imageName) == 0) {
					foundMatch = true;
					wcsncpy_s(liveBase, pe.szExeFile, _TRUNCATE);
				}
				break;
			}
		} while (Process32NextW(snap, &pe));
	}
	CloseHandle(snap);
	if (!foundMatch || is_excluded_game_basename(liveBase)) return 0;

	HANDLE hProc = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION,
		FALSE, h.pid);
	if (!hProc) return 0;
	if (!game_image_path_ok(hProc, liveBase)) {
		CloseHandle(hProc);
		return 0;
	}
	outProc = hProc;
	return h.pid;
}

void restore_game_boost(DWORD pid, ProcState& ps, const wchar_t* why) {
	if (!ps.gameBoosted) return;
	HANDLE hProc = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION,
		FALSE, pid);
	if (hProc) {
		init_d3dkmt();
		if (ps.gameGpuBeforeValid && g_setGpuPrio) g_setGpuPrio(hProc, ps.gameGpuBefore);
		if (ps.gameCpuBefore != 0) SetPriorityClass(hProc, ps.gameCpuBefore);
		DWORD gpuAfter = 0xffffffffu;
		if (g_getGpuPrio) g_getGpuPrio(hProc, &gpuAfter);
		DWORD cpuAfter = GetPriorityClass(hProc);
		log_line(L"game boost restored pid=%lu (%ls): gpuAfter=0x%lx cpuAfter=0x%lx", pid, why,
			static_cast<unsigned long>(gpuAfter), static_cast<unsigned long>(cpuAfter));
		CloseHandle(hProc);
	}
	ps.gameBoosted = false;
	ps.gameFailLogged = false;
}

void update_game_boost(std::map<DWORD, ProcState>& tracked) {
	if (!g_hintView) return;
	vp2_prio_hint::SharedBlock h{};
	bool readOk = vp2_prio_hint::read_consistent(g_hintView, &h);
	const uint64_t nowTick = GetTickCount64();
	bool fresh = readOk && (nowTick >= h.tickMs) && ((nowTick - h.tickMs) <= vp2_prio_hint::kStaleMs);
	bool validHint = fresh && h.magic == vp2_prio_hint::kMagic && h.pid != 0 && h.imageName[0] != L'\0';

	HANDLE hTarget = nullptr;
	uint32_t targetPid = 0;
	if (validHint) {
		targetPid = resolve_hint_target(hTarget, h);
		if (!targetPid && hTarget) { CloseHandle(hTarget); hTarget = nullptr; }
	}

	for (auto& kv : tracked) {
		if (kv.second.gameBoosted && kv.first != targetPid) {
			restore_game_boost(kv.first, kv.second, targetPid ? L"hint switched" : L"hint cleared/stale");
		}
	}

	if (targetPid && hTarget) {
		ProcState& ps = tracked[targetPid];
		FILETIME ct{}, et{}, kt{}, ut{};
		if (GetProcessTimes(hTarget, &ct, &et, &kt, &ut)) {
			if (!same_time(ps.createTime, ct)) ps = ProcState{};
			ps.createTime = ct;
		}
		init_d3dkmt();
		if (!ps.gameBoosted) {
			DWORD gpu0 = 0xffffffffu;
			long gpuGet0 = g_getGpuPrio ? g_getGpuPrio(hTarget, &gpu0) : -1;
			ps.gameGpuBefore = gpu0;
			ps.gameGpuBeforeValid = (gpuGet0 == 0 && gpu0 <= kGpuPrioRealtime);
			ps.gameCpuBefore = GetPriorityClass(hTarget);
		}
		DWORD gpuBefore = 0xffffffffu;
		if (g_getGpuPrio) g_getGpuPrio(hTarget, &gpuBefore);
		DWORD cpuBefore = GetPriorityClass(hTarget);
		DWORD gpuWant = (gpuBefore == kGpuPrioRealtime) ? kGpuPrioRealtime : kGameGpuPrio;
		DWORD cpuWant = (cpuBefore == kCpuPrioRealtime) ? kCpuPrioRealtime : kGameCpuPrio;
		if (gpuBefore != gpuWant || cpuBefore != cpuWant) {
			if (g_setGpuPrio && gpuBefore != gpuWant) g_setGpuPrio(hTarget, gpuWant);
			if (cpuBefore != cpuWant) SetPriorityClass(hTarget, cpuWant);
		}
		DWORD gpuAfter = 0xffffffffu;
		long gpuGetA = g_getGpuPrio ? g_getGpuPrio(hTarget, &gpuAfter) : -1;
		DWORD cpuAfter = GetPriorityClass(hTarget);
		if (!ps.gameBoosted || gpuBefore != gpuWant || cpuBefore != cpuWant
			|| gpuAfter != gpuWant || cpuAfter != cpuWant) {
			log_line(L"game boost pid=%lu before=0x%lx(after=0x%lx getNt=0x%08lx) cpu=0x%lx->0x%lx boostOk=%d",
				static_cast<unsigned long>(targetPid), static_cast<unsigned long>(gpuBefore), static_cast<unsigned long>(gpuAfter),
				static_cast<unsigned long>(gpuGetA), static_cast<unsigned long>(cpuBefore),
				static_cast<unsigned long>(cpuAfter),
				(gpuAfter == gpuWant && cpuAfter == cpuWant) ? 1 : 0);
		}
		ps.gameBoosted = true;
		ps.gameFailLogged = false;
		CloseHandle(hTarget);
	} else if (validHint && h.pid != 0) {
		// Hint named a plausible game PID, but live process validation refused it: log once per pid.
		HANDLE snap2 = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		bool aliveNow = false;
		if (snap2 != INVALID_HANDLE_VALUE) {
			PROCESSENTRY32W pe2{};
			pe2.dwSize = sizeof(pe2);
			if (Process32FirstW(snap2, &pe2)) {
				do {
					if (pe2.th32ProcessID == h.pid) { aliveNow = true; break; }
				} while (Process32NextW(snap2, &pe2));
			}
			CloseHandle(snap2);
		}
		if (aliveNow) {
			ProcState& ps = tracked[h.pid];
			if (!ps.gameFailLogged) {
				log_line(L"game boost refused for pid=%lu hintName=%ls (exited/mismatch/system path)", static_cast<unsigned long>(h.pid), h.imageName);
				ps.gameFailLogged = true;
			}
		}
	}
}

bool same_time(const FILETIME& a, const FILETIME& b) {
	return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime;
}

void process_one(const wchar_t* name, DWORD pid, DWORD gpuTarget, std::map<DWORD, ProcState>& tracked) {
	HANDLE hProc = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION,
		FALSE, pid);
	if (!hProc) {
		log_line(L"OpenProcess failed for %ls pid=%lu gle=%lu", name, pid, GetLastError());
		return;
	}

	FILETIME ct{}, et{}, kt{}, ut{};
	ProcState& ps = tracked[pid];
	if (GetProcessTimes(hProc, &ct, &et, &kt, &ut)) {
		if (ps.createTime.dwLowDateTime != 0 || ps.createTime.dwHighDateTime != 0) {
			if (!same_time(ps.createTime, ct)) {
				ps = ProcState{};
				ps.createTime = ct;
			}
		} else {
			ps.createTime = ct;
		}
	}

	init_d3dkmt();
	DWORD gpuBefore = 0xffffffffu;
	long gpuGet0 = -1, gpuSet = -1, gpuGet1 = -1;
	if (g_getGpuPrio) gpuGet0 = g_getGpuPrio(hProc, &gpuBefore);
	const bool gpuReadable = (gpuGet0 == 0);
	DWORD gpuWant = gpuTarget;
	if (gpuReadable && gpuBefore == kGpuPrioRealtime) gpuWant = kGpuPrioRealtime;

	DWORD cpuBefore = GetPriorityClass(hProc);
	DWORD cpuWant = (cpuBefore == kCpuPrioRealtime) ? kCpuPrioRealtime : kCpuPrioHigh;
	if (gpuReadable && gpuBefore != gpuWant) {
		if (g_setGpuPrio) gpuSet = g_setGpuPrio(hProc, gpuWant);
	}
	if (cpuBefore != cpuWant) {
		SetPriorityClass(hProc, cpuWant);
	}

	DWORD gpuAfter = 0xffffffffu;
	if (g_getGpuPrio) gpuGet1 = g_getGpuPrio(hProc, &gpuAfter);
	DWORD cpuAfter = GetPriorityClass(hProc);
	const bool gpuBeforeOk = !gpuReadable || gpuBefore == gpuWant;
	const bool gpuAfterOk = !gpuReadable || gpuAfter == gpuWant;
	const bool cpuBeforeOk = cpuBefore == cpuWant;
	const bool cpuAfterOk = cpuAfter == cpuWant;

	if (!ps.appliedLogged || !gpuBeforeOk || !gpuAfterOk || !cpuBeforeOk || !cpuAfterOk) {
		log_line(L"%ls pid=%lu targetGpu=0x%lx gpuPrio before=0x%lx setNt=0x%08lx after=0x%lx (getNt=0x%08lx) cpuClass before=0x%lx after=0x%lx",
			name, pid, static_cast<unsigned long>(gpuWant), static_cast<unsigned long>(gpuBefore), static_cast<unsigned long>(gpuSet),
			static_cast<unsigned long>(gpuAfter), static_cast<unsigned long>(gpuGet1),
			static_cast<unsigned long>(cpuBefore), static_cast<unsigned long>(cpuAfter));
		if (gpuAfterOk && cpuAfterOk) ps.appliedLogged = true;
	}

	CloseHandle(hProc);
}

void run_pass(std::map<DWORD, ProcState>& tracked) {
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) return;
	PROCESSENTRY32W pe{};
	pe.dwSize = sizeof(pe);
	if (Process32FirstW(snap, &pe)) {
		do {
			const wchar_t* nm = pe.szExeFile;
			DWORD gpuTarget = 0;
			if (is_vr_process_target(nm, &gpuTarget)) {
				wchar_t label[128];
				wcscpy_s(label, nm);
				for (wchar_t* p = label; *p; ++p) *p = static_cast<wchar_t>(towlower(*p));
				process_one(label, pe.th32ProcessID, gpuTarget, tracked);
			}
		} while (Process32NextW(snap, &pe));
	}
	CloseHandle(snap);

	update_game_boost(tracked);

	// Prune exited PIDs so PID reuse and map size stay bounded.
	for (auto it = tracked.begin(); it != tracked.end();) {
		HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, it->first);
		if (!h) {
			it = tracked.erase(it);
		} else {
			DWORD code = 0;
			bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
			CloseHandle(h);
			if (!alive) it = tracked.erase(it);
			else ++it;
		}
	}
}

DWORD WINAPI service_ctrl_handler(DWORD ctrl, DWORD, LPVOID, LPVOID) {
	switch (ctrl) {
	case SERVICE_CONTROL_STOP:
	case SERVICE_CONTROL_SHUTDOWN:
		if (g_serviceStatus.dwCurrentState != SERVICE_STOPPED) {
			g_serviceStatus.dwCurrentState = SERVICE_STOP_PENDING;
			g_serviceStatus.dwControlsAccepted = 0;
			g_serviceStatus.dwWaitHint = 5000;
			SetServiceStatus(g_serviceHandle, &g_serviceStatus);
		}
		if (g_stopEvent) SetEvent(g_stopEvent);
		return NO_ERROR;
	default:
		return NO_ERROR;
	}
}

void enable_self_debug_privilege() {
	HANDLE hTok = nullptr;
	if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hTok)) {
		enable_token_privilege(hTok, L"SeDebugPrivilege", nullptr);
		CloseHandle(hTok);
	}
}

void WINAPI service_main(DWORD, LPWSTR*) {
	g_consoleMode = false;
	g_serviceHandle = RegisterServiceCtrlHandlerExW(kServiceName, service_ctrl_handler, nullptr);
	if (!g_serviceHandle) return;

	g_serviceStatus = {};
	g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
	g_serviceStatus.dwCurrentState = SERVICE_START_PENDING;
	g_serviceStatus.dwControlsAccepted = 0;
	g_serviceStatus.dwWaitHint = 10000;
	SetServiceStatus(g_serviceHandle, &g_serviceStatus);

	enable_self_debug_privilege();
	init_service_hint_mapping();
	g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

	g_serviceStatus.dwCurrentState = SERVICE_RUNNING;
	g_serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
	g_serviceStatus.dwWaitHint = 0;
	SetServiceStatus(g_serviceHandle, &g_serviceStatus);
	log_line(L"service started; watching vrserver.exe and vrcompositor.exe; game hint map=%d name=%ls",
		g_hintView ? 1 : 0, vp2_prio_hint::kMappingName);

	std::map<DWORD, ProcState> tracked;
	while (g_stopEvent && WaitForSingleObject(g_stopEvent, 500) == WAIT_TIMEOUT) {
		run_pass(tracked);
	}
	run_pass(tracked);
	if (g_stopEvent) CloseHandle(g_stopEvent);
	g_stopEvent = nullptr;

	log_line(L"service stopped");
	g_serviceStatus.dwCurrentState = SERVICE_STOPPED;
	g_serviceStatus.dwControlsAccepted = 0;
	SetServiceStatus(g_serviceHandle, &g_serviceStatus);
}

std::wstring quote_arg_path(const std::wstring& p) {
	std::wstring out = L"\"";
	out += p;
	out += L"\"";
	return out;
}

int install_service() {
	wchar_t selfPath[MAX_PATH];
	DWORD n = GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
	if (n == 0 || n >= MAX_PATH) {
		wprintf(L"GetModuleFileName failed gle=%lu\n", GetLastError());
		return 1;
	}
	std::wstring cmd = quote_arg_path(selfPath) + L" --service";

	SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
	if (!scm) {
		wprintf(L"OpenSCManager failed gle=%lu (run elevated)\n", GetLastError());
		return 1;
	}
	SC_HANDLE svc = CreateServiceW(scm, kServiceName, kServiceDisplay,
		SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
		cmd.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
	if (!svc) {
		DWORD err = GetLastError();
		if (err == ERROR_SERVICE_EXISTS) {
			svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS | SERVICE_START);
			if (svc) {
				ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
					cmd.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, kServiceDisplay);
			}
		}
		if (!svc) {
			wprintf(L"Create/Open service failed gle=%lu\n", err == ERROR_SERVICE_EXISTS ? GetLastError() : err);
			CloseServiceHandle(scm);
			return 1;
		}
	}

	SERVICE_FAILURE_ACTIONS actions{};
	actions.dwResetPeriod = 86400;
	actions.cActions = 3;
	SC_ACTION act[3] = {
		{SC_ACTION_RESTART, 5000},
		{SC_ACTION_RESTART, 5000},
		{SC_ACTION_RESTART, 10000},
	};
	actions.lpsaActions = act;
	ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &actions);

	if (!StartServiceW(svc, 0, nullptr)) {
		DWORD err = GetLastError();
		if (err != ERROR_SERVICE_ALREADY_RUNNING) {
			wprintf(L"StartService failed gle=%lu (service registered for next boot)\n", err);
		} else {
			wprintf(L"Service already running (registered auto-start).\n");
		}
	} else {
		wprintf(L"Service installed and started (LocalSystem, auto-start): %ls\n", kServiceName);
	}
	CloseServiceHandle(svc);
	CloseServiceHandle(scm);
	return 0;
}

int uninstall_service() {
	SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
	if (!scm) {
		wprintf(L"OpenSCManager failed gle=%lu (run elevated)\n", GetLastError());
		return 1;
	}
	SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
	if (!svc) {
		DWORD err = GetLastError();
		CloseServiceHandle(scm);
		if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
			wprintf(L"Service not installed.\n");
			return 0;
		}
		wprintf(L"OpenService failed gle=%lu\n", err);
		return 1;
	}
	SERVICE_STATUS_PROCESS ssp{};
	DWORD needed = 0;
	ControlService(svc, SERVICE_CONTROL_STOP, reinterpret_cast<LPSERVICE_STATUS>(&ssp));
	for (int i = 0; i < 40; ++i) {
		if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
			reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed)) break;
		if (ssp.dwCurrentState == SERVICE_STOPPED) break;
		Sleep(250);
	}
	BOOL ok = DeleteService(svc);
	DWORD err = GetLastError();
	CloseServiceHandle(svc);
	CloseServiceHandle(scm);
	wprintf(L"DeleteService %ls gle=%lu\n", ok ? L"ok" : L"failed", err);
	return ok ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
	if (argc >= 2) {
		if (_wcsicmp(argv[1], L"--service") == 0) {
			g_consoleMode = false;
			SERVICE_TABLE_ENTRYW table[] = {
				{const_cast<LPWSTR>(kServiceName), service_main},
				{nullptr, nullptr},
			};
			if (!StartServiceCtrlDispatcherW(table)) {
				return static_cast<int>(GetLastError());
			}
			return 0;
		}
		if (_wcsicmp(argv[1], L"--install") == 0) return install_service();
		if (_wcsicmp(argv[1], L"--uninstall") == 0) return uninstall_service();
		if (_wcsicmp(argv[1], L"--once") == 0) {
			g_consoleMode = true;
			enable_self_debug_privilege();
			init_service_hint_mapping();
			std::map<DWORD, ProcState> tracked;
			run_pass(tracked);
			return 0;
		}
		if (_wcsicmp(argv[1], L"--self-test") == 0) {
			g_consoleMode = true;
			bool ok = true;
			wchar_t localName[128];
			swprintf_s(localName, _countof(localName), L"Local\\VP2GamePrioHintSelfTest_%lu", GetCurrentProcessId());
			HANDLE hMap = nullptr;
			vp2_prio_hint::SharedBlock* view = nullptr;
			bool created = create_hint_mapping_named(localName, hMap, view);
			printf("self-test mapping created=%d name=%ls\n", created ? 1 : 0, localName);
			ok = ok && created;

			vp2_prio_hint::write_block(view, 12345, 1000000ull, L"Pistol Whip.exe");
			vp2_prio_hint::SharedBlock rb{};
			bool rOk = vp2_prio_hint::read_consistent(view, &rb);
			bool fieldsOk = rOk && rb.magic == vp2_prio_hint::kMagic && rb.pid == 12345
				&& rb.tickMs == 1000000ull && wcscmp(rb.imageName, L"Pistol Whip.exe") == 0 && (rb.seq % 2 == 0);
			printf("self-test roundtrip readOk=%d fieldsOk=%d seq=%llu pid=%lu tickMs=%llu name=%ls\n",
				rOk ? 1 : 0, fieldsOk ? 1 : 0, static_cast<unsigned long long>(rb.seq),
				static_cast<unsigned long>(rb.pid), static_cast<unsigned long long>(rb.tickMs), rb.imageName);
			ok = ok && fieldsOk;

			for (int i = 0; i < 200; ++i) {
				vp2_prio_hint::write_block(view, static_cast<uint32_t>(1000 + i), static_cast<uint64_t>(2000000 + i), L"Game.exe");
				vp2_prio_hint::SharedBlock tmp{};
				bool oneOk = vp2_prio_hint::read_consistent(view, &tmp)
					&& tmp.pid == static_cast<uint32_t>(1000 + i) && (tmp.seq % 2 == 0);
				if (!oneOk) ok = false;
			}
			printf("self-test 200 consecutive seqlock writes consistent: %d\n", ok ? 1 : 0);

			struct NameCase { const wchar_t* name; bool expectedExcluded; };
			const NameCase cases[] = {
				{L"lsass.exe", true}, {L"svchost.exe", true}, {L"vrserver.exe", true},
				{L"vrcompositor.exe", true}, {L"steamtours.exe", true}, {L"fpsVR.exe", true},
				{L"Pistol Whip.exe", false}, {L"CYBRID-Win64-Shipping.exe", false}, {L"", true},
			};
			int exclPass = 0, exclTotal = 0;
			for (const auto& c : cases) {
				bool got = is_excluded_game_basename(c.name);
				++exclTotal;
				if (got == c.expectedExcluded) ++exclPass;
				else ok = false;
			}
			printf("self-test exclude-name cases passed=%d/%d\n", exclPass, exclTotal);

			struct VrCase { const wchar_t* name; bool expected; DWORD expectedGpu; };
			const VrCase vrCases[] = {
				{L"vrserver.exe", true, kGpuPrioRealtime}, {L"vrcompositor.exe", true, kGpuPrioRealtime},
				{L"vrmonitor.exe", true, kGpuPrioHigh}, {L"vrclient_x64.exe", true, kGpuPrioHigh},
				{L"VRwebhelper.exe", true, kGpuPrioHigh}, {L"SteamVR_Room_Setup.exe", true, kGpuPrioHigh},
				{L"steamtours.exe", true, kGpuPrioHigh}, {L"steam.exe", false, 0},
				{L"Pistol Whip.exe", false, 0}, {L"flashlight.exe", false, 0},
			};
			int vrPass = 0, vrTotal = 0;
			for (const auto& c : vrCases) {
				DWORD target = 0;
				bool got = is_vr_process_target(c.name, &target);
				++vrTotal;
				if (got == c.expected && (!got || target == c.expectedGpu)) ++vrPass;
				else ok = false;
			}
			printf("self-test vr-process target cases passed=%d/%d\n", vrPass, vrTotal);

			bool p1 = path_is_under_dir_ci(L"C:\\Windows\\System32\\foo.exe", L"C:\\Windows");
			bool p2 = path_is_under_dir_ci(L"C:\\Games\\Game.exe", L"C:\\Windows");
			bool p3 = path_is_under_dir_ci(L"C:\\Windows2\\game.exe", L"C:\\Windows");
			printf("self-test path-boundary checks: sys32=%d(other win) game=%d(other win) win2=%d(other win)\n", p1 ? 1 : 0, p2 ? 1 : 0, p3 ? 1 : 0);
			ok = ok && p1 && !p2 && !p3;

			if (view) UnmapViewOfFile(view);
			if (hMap) CloseHandle(hMap);
			printf("SELF-TEST %s\n", ok ? "PASS" : "FAIL");
			return ok ? 0 : 1;
		}
	}
	wprintf(L"Usage: vp2-prio-helper.exe [--install | --uninstall | --once | --self-test | --service]\n");
	return 2;
}
