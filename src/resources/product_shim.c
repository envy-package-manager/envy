// envy's Windows product shim, stamped as bin\<product>.exe: every copy is these bytes and
// the file's name is the product. CreateProcess finds an .exe by bare name, and an .exe's
// caller quotes its arguments for the C runtime, never for cmd. So the shim keeps cmd off
// the argument path: its whole command line reaches envy through the environment.
//
//   ENVY_SHIM          the product: this file's name as stored, less ".exe"
//   ENVY_SHIM_CMDLINE  GetCommandLineW(), argv[0] included
//   "<system32>\cmd.exe" /d /e:on /v:off /s /c ""<bin>\envy.bat""
//
// envy.bat resolves and runs envy as it does for any command, passing `--project <bin>`
// and nothing else; envy then splits ENVY_SHIM_CMDLINE by the C runtime's rules and runs
// `product --run` (product_shim.h). No CRT, kernel32 only. CMakeLists.txt builds it, and
// cmake/scripts/stamp_product_shim.py writes the envy-managed line into its DOS header.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define N 32768  // the longest path or command line Windows has, terminator included

// Zero-filled by the loader: no CRT to clear a stack frame, and no file bytes either.
static WCHAR g_self[N];           // this file; then its directory
static WCHAR g_cmd[N];            // cmd.exe's command line
static WIN32_FIND_DATAW g_found;  // this file's stored name: `TOOL` may start tool.exe
static STARTUPINFOW g_si;
static PROCESS_INFORMATION g_pi;

// The console delivers Ctrl-C to envy and the tool; the shim waits for their verdict. A
// handler rather than SetConsoleCtrlHandler(NULL, TRUE), whose flag children inherit.
static BOOL WINAPI ignore_ctrl(DWORD type) {
  (void)type;
  return TRUE;
}

// Exit 1, not GetLastError(): one import fewer keeps .idata in a single file block.
static __declspec(noreturn) void fail(void) {
  static char const msg[] = "envy: product shim cannot start envy.bat\r\n";
  DWORD written;
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), msg, sizeof msg - 1, &written, NULL);
  ExitProcess(1);
}

// Out of line: three inlined copies cost more than the calls.
static __declspec(noinline) WCHAR *put(WCHAR *d, WCHAR const *s) {
  while ((*d = *s++) != 0) { ++d; }
  return d;
}

__declspec(noreturn) void shim_main(void) {
  DWORD const n = GetModuleFileNameW(NULL, g_self, N);
  if (!n || n >= N) { fail(); }
  // The search handle dies with the process; FindClose would only add an import.
  if (FindFirstFileW(g_self, &g_found) == INVALID_HANDLE_VALUE) { fail(); }

  WCHAR *end = g_found.cFileName;
  while (*end) { ++end; }
  if (end - g_found.cFileName <= 4) { fail(); }
  end[-4] = 0;  // ".exe"
  if (!SetEnvironmentVariableW(L"ENVY_SHIM", g_found.cFileName) ||
      !SetEnvironmentVariableW(L"ENVY_SHIM_CMDLINE", GetCommandLineW())) {
    fail();
  }

  WCHAR *dir_end = g_self + n;  // absolute: a backslash precedes the name
  while (dir_end[-1] != L'\\') { --dir_end; }
  *dir_end = 0;

  WCHAR *p = g_cmd;
  *p++ = L'"';
  UINT const sys = GetSystemDirectoryW(p, MAX_PATH);
  if (!sys || sys >= MAX_PATH) { fail(); }
  p = put(p + sys, L"\\cmd.exe\" /d /e:on /v:off /s /c \"\"");
  p = put(p, g_self);
  put(p, L"envy.bat\"\"");

  SetConsoleCtrlHandler(ignore_ctrl, TRUE);
  g_si.cb = sizeof g_si;
  if (!CreateProcessW(NULL, g_cmd, NULL, NULL, TRUE, 0, NULL, NULL, &g_si, &g_pi)) {
    fail();
  }
  WaitForSingleObject(g_pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(g_pi.hProcess, &code);
  ExitProcess(code);
}
