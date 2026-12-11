// envy's Windows product shim, stamped as bin\<product>.exe: every copy is these bytes and
// the file's name is the product. CreateProcess finds an .exe by bare name, and an .exe's
// caller quotes its arguments for the C runtime, never for cmd. So the shim keeps cmd off
// the argument path: its whole command line reaches envy through the environment.
//
//   ENVY_SHIM          the product: this file's name as run, less ".exe" (`TOOL` may start
//                      tool.exe; envy reads the stored spelling from the bin dir)
//   ENVY_SHIM_CMDLINE  GetCommandLineW(), argv[0] included
//   ENVY_SHIM_CWD      the caller's directory, which cmd drops when it is a UNC path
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
static WCHAR g_self[N];             // this file; then <bin>\envy.bat
static WCHAR g_name[N];             // this file's name, less ".exe"
static WCHAR g_cwd[N];              // the caller's directory
static WCHAR g_sys[MAX_PATH];       // system32
static WCHAR g_cmd[MAX_PATH + N];   // cmd.exe's command line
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

// Out of line: inlined copies cost more than the calls. Returns the terminator.
static __declspec(noinline) WCHAR *put(WCHAR *d, WCHAR const *s) {
  while ((*d = *s++) != 0) { ++d; }
  return d;
}

__declspec(noreturn) void shim_main(void) {
  DWORD const n = GetModuleFileNameW(NULL, g_self, N);
  if (!n || n >= N - 8) { fail(); }  // room for envy.bat in place of the name
  WCHAR *dir_end = g_self + n;      // absolute: a backslash precedes the name
  while (dir_end[-1] != L'\\') { --dir_end; }
  WCHAR *const name_end = put(g_name, dir_end);
  if (name_end - g_name <= 4) { fail(); }
  name_end[-4] = 0;  // ".exe"
  put(dir_end, L"envy.bat");
  DWORD const cwd = GetCurrentDirectoryW(N, g_cwd);
  if (!cwd || cwd >= N || !SetEnvironmentVariableW(L"ENVY_SHIM", g_name) ||
      !SetEnvironmentVariableW(L"ENVY_SHIM_CMDLINE", GetCommandLineW()) ||
      !SetEnvironmentVariableW(L"ENVY_SHIM_CWD", g_cwd)) {
    fail();
  }

  UINT const sys = GetSystemDirectoryW(g_sys, MAX_PATH);
  if (!sys || sys >= MAX_PATH) { fail(); }
  // cmd can't run a \\?\ path, which a caller's canonicalized one may be.
  WCHAR const *bat = g_self;
  if (bat[0] == L'\\' && bat[1] == L'\\' && bat[2] == L'?' && bat[3] == L'\\') { bat += 4; }
  g_cmd[0] = L'"';
  WCHAR *p = put(g_cmd + 1, g_sys);
  p = put(p, L"\\cmd.exe\" /d /e:on /v:off /s /c \"\"");
  put(put(p, bat), L"\"\"");

  SetConsoleCtrlHandler(ignore_ctrl, TRUE);
  g_si.cb = sizeof g_si;
  // cmd refuses a UNC directory, saying so on the tool's stderr: it starts in system32, and
  // envy goes back to ENVY_SHIM_CWD.
  WCHAR const *const dir = g_cwd[0] == L'\\' && g_cwd[1] == L'\\' ? g_sys : NULL;
  if (!CreateProcessW(NULL, g_cmd, NULL, NULL, TRUE, 0, NULL, dir, &g_si, &g_pi)) {
    fail();
  }
  WaitForSingleObject(g_pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(g_pi.hProcess, &code);
  ExitProcess(code);
}
