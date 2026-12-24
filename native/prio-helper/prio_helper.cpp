// Elevated Windows service helper for Vive Pro 2 driver on Windows.
// Applies and verifies GPU scheduling priority class REALTIME (5) and CPU
// HIGH_PRIORITY_CLASS on SteamVR's vrserver.exe and vrcompositor.exe (the host of
// lvr009), and enables SeIncreaseBasePriorityPrivilege on their tokens.
// Designed after HTC's ViveAgentService -> ViveVRCompositorHelper chain, but as a
// single small service with no IPC surface and a local log of verified values.

#include <windows.h>
#include <winsvc.h>
#include <tlhelp32.h>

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
constexpr DWORD kCpuPrioHigh = HIGH_PRIORITY_CLASS;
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
	bool privilegeLogged = false;
	bool appliedLogged = false;
};

bool same_time(const FILETIME& a, const FILETIME& b) {
	return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime;
}

void process_one(const wchar_t* name, DWORD pid, std::map<DWORD, ProcState>& tracked) {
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

	DWORD cpuBefore = GetPriorityClass(hProc);
	if (gpuBefore != kGpuPrioRealtime || cpuBefore != kCpuPrioHigh) {
		if (g_setGpuPrio) gpuSet = g_setGpuPrio(hProc, kGpuPrioRealtime);
		SetPriorityClass(hProc, kCpuPrioHigh);
	}

	DWORD gpuAfter = 0xffffffffu;
	if (g_getGpuPrio) gpuGet1 = g_getGpuPrio(hProc, &gpuAfter);
	DWORD cpuAfter = GetPriorityClass(hProc);

	if (!ps.appliedLogged || gpuBefore != kGpuPrioRealtime || cpuBefore != kCpuPrioHigh
		|| gpuAfter != kGpuPrioRealtime || cpuAfter != kCpuPrioHigh) {
		log_line(L"%ls pid=%lu gpuPrio before=0x%lx setNt=0x%08lx after=0x%lx (getNt=0x%08lx) cpuClass before=0x%lx after=0x%lx",
			name, pid, static_cast<unsigned long>(gpuBefore), static_cast<unsigned long>(gpuSet),
			static_cast<unsigned long>(gpuAfter), static_cast<unsigned long>(gpuGet1),
			static_cast<unsigned long>(cpuBefore), static_cast<unsigned long>(cpuAfter));
		if (gpuAfter == kGpuPrioRealtime && cpuAfter == kCpuPrioHigh) ps.appliedLogged = true;
	}

	if (!ps.privilegeLogged) {
		HANDLE hTok = nullptr;
		if (OpenProcessToken(hProc, TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hTok)) {
			DWORD perr = 0;
			bool ok = enable_token_privilege(hTok, L"SeIncreaseBasePriorityPrivilege", &perr);
			log_line(L"%ls pid=%lu enable SeIncreaseBasePriorityPrivilege ok=%d gle=%lu",
				name, pid, ok ? 1 : 0, perr);
			CloseHandle(hTok);
		} else {
			log_line(L"%ls pid=%lu OpenProcessToken failed gle=%lu", name, pid, GetLastError());
		}
		ps.privilegeLogged = true;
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
			bool isTarget = _wcsicmp(nm, L"vrserver.exe") == 0 || _wcsicmp(nm, L"vrcompositor.exe") == 0;
			if (isTarget) {
				wchar_t label[64];
				wcscpy_s(label, nm);
				for (wchar_t* p = label; *p; ++p) *p = static_cast<wchar_t>(towlower(*p));
				process_one(label, pe.th32ProcessID, tracked);
			}
		} while (Process32NextW(snap, &pe));
	}
	CloseHandle(snap);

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
	g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

	g_serviceStatus.dwCurrentState = SERVICE_RUNNING;
	g_serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
	g_serviceStatus.dwWaitHint = 0;
	SetServiceStatus(g_serviceHandle, &g_serviceStatus);
	log_line(L"service started; watching vrserver.exe and vrcompositor.exe");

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
			std::map<DWORD, ProcState> tracked;
			run_pass(tracked);
			return 0;
		}
	}
	wprintf(L"Usage: vp2-prio-helper.exe [--install | --uninstall | --once | --service]\n");
	return 2;
}
