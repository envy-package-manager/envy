// envy's Windows product shim, stamped as bin\<product>.exe: every copy is these bytes and
// the file's name is the product. CreateProcess finds an .exe by bare name, and an .exe's
// caller quotes its arguments for the C runtime, never for cmd. So the shim keeps cmd off
// the argument path: its whole command line reaches envy through the environment.
//
//   ENVY_SHIM          this file's path as run, less a \\?\ prefix: envy takes the product
//                      from the name the file is stored by, not the caller's spelling
//   ENVY_SHIM_CMDLINE  GetCommandLineW(), argv[0] included
//   ENVY_SHIM_CWD      the caller's directory, which cmd drops when it is a UNC path
//   "<system32>\cmd.exe" /d /e:on /v:off /s /c ""%ENVY_SHIM%\..\envy.bat""
//
// cmd expands %ENVY_SHIM% once and never rescans it, so no byte of the path is cmd syntax
// (`%`, `!`, `^`, `&`), and `..` is lexical: the path names <bin>\envy.bat. envy.bat
// resolves and runs envy as it does for any command, passing `--project <bin>` and nothing
// else; envy then splits ENVY_SHIM_CMDLINE by the C runtime's rules and runs `bin <name>`
// (product_shim.h). No CRT, kernel32 only. CMakeLists.txt builds it, and
// cmake/scripts/stamp_product_shim.py writes the envy-managed line into its DOS header.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define N 32768  // the longest path or command line Windows has, terminator included

// cmd.exe's command line, after `"<system32>`.
static WCHAR const kCmdTail[] =
    L"\\cmd.exe\" /d /e:on /v:off /s /c \"\"%ENVY_SHIM%\\..\\envy.bat\"\"";

// Zero-filled by the loader: no CRT to clear a stack frame, and no file bytes either.
static WCHAR g_self[N];        // this file
static WCHAR g_cwd[N];         // the caller's directory
static WCHAR g_sys[MAX_PATH];  // system32
static WCHAR g_cmd[1 + MAX_PATH + sizeof kCmdTail / sizeof *kCmdTail];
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
  if (!n || n >= N) { fail(); }
  // cmd can't run a \\?\ path, which a caller's canonicalized one may be; \\?\UNC\srv\sh
  // is \\srv\sh.
  WCHAR *self = g_self;
  if (self[0] == L'\\' && self[1] == L'\\' && self[2] == L'?' && self[3] == L'\\') {
    self += 4;
    if ((self[0] | 0x20) == L'u' && (self[1] | 0x20) == L'n' && (self[2] | 0x20) == L'c' &&
        self[3] == L'\\') {
      self += 2;
      self[0] = L'\\';
    }
  }
  DWORD const cwd = GetCurrentDirectoryW(N, g_cwd);
  if (!cwd || cwd >= N || !SetEnvironmentVariableW(L"ENVY_SHIM", self) ||
      !SetEnvironmentVariableW(L"ENVY_SHIM_CMDLINE", GetCommandLineW()) ||
      !SetEnvironmentVariableW(L"ENVY_SHIM_CWD", g_cwd)) {
    fail();
  }

  UINT const sys = GetSystemDirectoryW(g_sys, MAX_PATH);
  if (!sys || sys >= MAX_PATH) { fail(); }
  g_cmd[0] = L'"';
  put(put(g_cmd + 1, g_sys), kCmdTail);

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
