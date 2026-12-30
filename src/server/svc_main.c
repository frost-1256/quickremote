#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <wtsapi32.h>
#include <stdio.h>
#include <stdbool.h>
#include <wchar.h>

static const wchar_t *SVC_NAME    = L"QuickRemoteService";
static const wchar_t *SVC_DISPLAY = L"QuickRemote Ultra-Low-Latency Host Service";

static SERVICE_STATUS        g_svc_status;
static SERVICE_STATUS_HANDLE g_svc_handle = NULL;
static HANDLE                g_stop_event = NULL;
static HANDLE                g_sess_event = NULL;

static int      g_saved_argc = 0;
static wchar_t **g_saved_argv = NULL;

static void report_status(DWORD state, DWORD exit_code, DWORD wait_hint) {
    if (!g_svc_handle) return;
    g_svc_status.dwServiceType      = SERVICE_WIN32_OWN_PROCESS;
    g_svc_status.dwCurrentState     = state;
    g_svc_status.dwWin32ExitCode    = exit_code;
    g_svc_status.dwWaitHint         = wait_hint;
    g_svc_status.dwControlsAccepted = (state == SERVICE_RUNNING)
        ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE)
        : 0;
    SetServiceStatus(g_svc_handle, &g_svc_status);
}

static DWORD WINAPI svc_ctrl_handler(DWORD ctrl, DWORD event_type, LPVOID event_data, LPVOID ctx) {
    (void)event_data; (void)ctx;
    switch (ctrl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report_status(SERVICE_STOP_PENDING, NO_ERROR, 3000);
            if (g_stop_event) SetEvent(g_stop_event);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE:
            if (event_type == WTS_CONSOLE_CONNECT ||
                event_type == WTS_CONSOLE_DISCONNECT ||
                event_type == WTS_SESSION_LOGON ||
                event_type == WTS_SESSION_UNLOCK) {
                if (g_sess_event) SetEvent(g_sess_event);
            }
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static bool build_host_paths(wchar_t *host_exe, size_t exe_cap, wchar_t *host_dir, size_t dir_cap, wchar_t *cmdline, size_t cmd_cap) {
    wchar_t self_path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, self_path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;

    wchar_t *slash = wcsrchr(self_path, L'\\');
    if (!slash) return false;
    size_t dir_len = (size_t)(slash - self_path);
    if (dir_len + 1 >= dir_cap) return false;
    wcsncpy(host_dir, self_path, dir_len);
    host_dir[dir_len] = L'\0';

    _snwprintf(host_exe, exe_cap, L"%ls\\quickremote-host.exe", host_dir);
    host_exe[exe_cap - 1] = L'\0';

    // Forward all extra args passed to the service (or sensible defaults)
    int pos = _snwprintf(cmdline, cmd_cap, L"\"%ls\"", host_exe);
    if (pos < 0) return false;

    if (g_saved_argc <= 1) {
        _snwprintf(cmdline + pos, cmd_cap - (size_t)pos, L" --444 --port 47990 --bitrate 6 --fec 20");
    } else {
        for (int i = 1; i < g_saved_argc; i++) {
            int added = _snwprintf(cmdline + pos, cmd_cap - (size_t)pos, L" %ls", g_saved_argv[i]);
            if (added < 0 || (size_t)(pos + added) >= cmd_cap) break;
            pos += added;
        }
    }
    cmdline[cmd_cap - 1] = L'\0';
    return true;
}

static HANDLE spawn_host_in_session(DWORD session_id) {
    if (session_id == 0xFFFFFFFFu) return NULL;

    wchar_t host_exe[MAX_PATH];
    wchar_t host_dir[MAX_PATH];
    wchar_t cmdline[2048];
    if (!build_host_paths(host_exe, MAX_PATH, host_dir, MAX_PATH, cmdline, 2048)) return NULL;

    HANDLE self_tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &self_tok)) return NULL;

    HANDLE dup_tok = NULL;
    BOOL ok = DuplicateTokenEx(
        self_tok,
        MAXIMUM_ALLOWED,
        NULL,
        SecurityImpersonation,
        TokenPrimary,
        &dup_tok
    );
    CloseHandle(self_tok);
    if (!ok || !dup_tok) return NULL;

    // Retarget LocalSystem token into active console Session 1+ (already System integrity -> UIPI bypass for UAC/Winlogon)
    if (!SetTokenInformation(dup_tok, TokenSessionId, &session_id, sizeof(session_id))) {
        CloseHandle(dup_tok);
        return NULL;
    }

    // Redirect worker stderr to svc_host.log for zero-guesswork diagnostics
    wchar_t log_path[MAX_PATH];
    _snwprintf(log_path, MAX_PATH, L"%ls\\svc_host.log", host_dir);
    log_path[MAX_PATH - 1] = L'\0';
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE h_log = CreateFileW(log_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb        = sizeof(si);
    si.lpDesktop = (LPWSTR)L"winsta0\\default";
    if (h_log != INVALID_HANDLE_VALUE) {
        si.dwFlags    = STARTF_USESTDHANDLES;
        si.hStdOutput = h_log;
        si.hStdError  = h_log;
        si.hStdInput  = INVALID_HANDLE_VALUE;
    }

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    ok = CreateProcessAsUserW(
        dup_tok,
        host_exe,
        cmdline,
        NULL,
        NULL,
        (h_log != INVALID_HANDLE_VALUE) ? TRUE : FALSE,
        CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS,
        NULL,
        host_dir,
        &si,
        &pi
    );
    CloseHandle(dup_tok);
    if (h_log != INVALID_HANDLE_VALUE) CloseHandle(h_log);
    if (!ok) return NULL;

    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static void terminate_worker(HANDLE *worker) {
    if (!worker || !*worker) return;
    TerminateProcess(*worker, 0);
    WaitForSingleObject(*worker, 2000);
    CloseHandle(*worker);
    *worker = NULL;
}

static void WINAPI svc_main(DWORD argc, LPWSTR *argv) {
    (void)argc; (void)argv;
    g_svc_handle = RegisterServiceCtrlHandlerExW(SVC_NAME, svc_ctrl_handler, NULL);
    if (!g_svc_handle) return;

    report_status(SERVICE_START_PENDING, NO_ERROR, 3000);
    g_stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_sess_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_stop_event || !g_sess_event) {
        report_status(SERVICE_STOPPED, GetLastError(), 0);
        return;
    }
    report_status(SERVICE_RUNNING, NO_ERROR, 0);

    HANDLE worker = NULL;
    DWORD  worker_sess = 0xFFFFFFFFu;

    while (WaitForSingleObject(g_stop_event, 0) != WAIT_OBJECT_0) {
        DWORD active_sess = WTSGetActiveConsoleSessionId();
        if (active_sess != 0xFFFFFFFFu && (!worker || worker_sess != active_sess)) {
            terminate_worker(&worker);
            worker = spawn_host_in_session(active_sess);
            if (worker) {
                worker_sess = active_sess;
            } else {
                // Retry after short sleep (e.g. during early boot before Winlogon starts)
                HANDLE evs[2] = { g_stop_event, g_sess_event };
                WaitForMultipleObjects(2, evs, FALSE, 1500);
                continue;
            }
        }

        if (worker) {
            HANDLE wait_list[3] = { g_stop_event, g_sess_event, worker };
            DWORD r = WaitForMultipleObjects(3, wait_list, FALSE, 5000);
            if (r == WAIT_OBJECT_0) {
                break; // Stop requested
            } else if (r == WAIT_OBJECT_0 + 2) {
                // Worker exited -> close handle and respawn cleanly
                CloseHandle(worker);
                worker = NULL;
                worker_sess = 0xFFFFFFFFu;
                WaitForSingleObject(g_stop_event, 1000);
            }
        } else {
            HANDLE evs[2] = { g_stop_event, g_sess_event };
            WaitForMultipleObjects(2, evs, FALSE, 2000);
        }
    }

    terminate_worker(&worker);
    CloseHandle(g_sess_event);
    CloseHandle(g_stop_event);
    report_status(SERVICE_STOPPED, NO_ERROR, 0);
}

static void enable_software_sas_policy(void) {
    HKEY key = NULL;
    if (RegCreateKeyExW(
            HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System",
            0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL) == ERROR_SUCCESS) {
        DWORD val = 1; // Allow services to simulate Ctrl+Alt+Del via SendSAS(FALSE)
        RegSetValueExW(key, L"SoftwareSASGeneration", 0, REG_DWORD, (const BYTE *)&val, sizeof(val));
        RegCloseKey(key);
    }
}

static int install_service(int argc, wchar_t **argv) {
    wchar_t self_path[MAX_PATH];
    if (!GetModuleFileNameW(NULL, self_path, MAX_PATH)) return 1;

    wchar_t bin_path[2048];
    int pos = _snwprintf(bin_path, 2048, L"\"%ls\"", self_path);
    for (int i = 2; i < argc; i++) {
        int added = _snwprintf(bin_path + pos, 2048 - (size_t)pos, L" %ls", argv[i]);
        if (added < 0 || pos + added >= 2048) break;
        pos += added;
    }

    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        fwprintf(stderr, L"[svc] OpenSCManager failed (run as Administrator): err=%lu\n", GetLastError());
        return 1;
    }

    SC_HANDLE svc = OpenServiceW(scm, SVC_NAME, SERVICE_CHANGE_CONFIG | SERVICE_START);
    if (svc) {
        ChangeServiceConfigW(
            svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
            bin_path, NULL, NULL, NULL, L"LocalSystem", NULL, SVC_DISPLAY
        );
        fwprintf(stderr, L"[svc] Updated existing service '%ls'\n", SVC_NAME);
    } else {
        svc = CreateServiceW(
            scm, SVC_NAME, SVC_DISPLAY,
            SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL,
            bin_path,
            NULL, NULL, NULL,
            L"LocalSystem", NULL
        );
        if (!svc) {
            fwprintf(stderr, L"[svc] CreateService failed: err=%lu\n", GetLastError());
            CloseServiceHandle(scm);
            return 1;
        }
        fwprintf(stderr, L"[svc] Installed service '%ls' (LocalSystem, AutoStart)\n", SVC_NAME);
    }

    // Configure auto-restart on crash
    SC_ACTION actions[3] = {
        { SC_ACTION_RESTART, 2000 },
        { SC_ACTION_RESTART, 5000 },
        { SC_ACTION_RESTART, 10000 },
    };
    SERVICE_FAILURE_ACTIONSW fa;
    memset(&fa, 0, sizeof(fa));
    fa.dwResetPeriod = 86400;
    fa.cActions      = 3;
    fa.lpsaActions   = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    enable_software_sas_policy();
    StartServiceW(svc, 0, NULL);

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

static int uninstall_service(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        fwprintf(stderr, L"[svc] OpenSCManager failed (run as Administrator): err=%lu\n", GetLastError());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, SVC_NAME, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
    if (!svc) {
        fwprintf(stderr, L"[svc] Service '%ls' not found\n", SVC_NAME);
        CloseServiceHandle(scm);
        return 0;
    }
    SERVICE_STATUS st;
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    Sleep(500);
    BOOL ok = DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    fwprintf(stderr, L"[svc] Uninstalled '%ls' (ok=%d)\n", SVC_NAME, (int)ok);
    return ok ? 0 : 1;
}

int main(void) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    g_saved_argc = argc;
    g_saved_argv = argv;

    if (argc >= 2) {
        if (wcscmp(argv[1], L"--install") == 0) {
            int rc = install_service(argc, argv);
            LocalFree(argv);
            return rc;
        }
        if (wcscmp(argv[1], L"--uninstall") == 0) {
            int rc = uninstall_service();
            LocalFree(argv);
            return rc;
        }
        if (wcscmp(argv[1], L"--help") == 0 || wcscmp(argv[1], L"-h") == 0) {
            fwprintf(stderr,
                L"QuickRemote Session 0 Service (Lock Screen / UAC / Ctrl+Alt+Del SAS)\n"
                L"  quickremote-svc.exe --install [--444 --port 47990 --bitrate 6 --fec 20 ...]\n"
                L"  quickremote-svc.exe --uninstall\n");
            LocalFree(argv);
            return 0;
        }
    }

    SERVICE_TABLE_ENTRYW table[] = {
        { (LPWSTR)SVC_NAME, svc_main },
        { NULL, NULL },
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        DWORD err = GetLastError();
        fwprintf(stderr, L"[svc] StartServiceCtrlDispatcherW failed (err=%lu). Use --install to register as a Windows Service.\n", err);
        LocalFree(argv);
        return 1;
    }

    LocalFree(argv);
    return 0;
}
