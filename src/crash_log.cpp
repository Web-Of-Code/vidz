#include "crash_log.h"

#include <windows.h>
#include <dbghelp.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

LONG WINAPI write_crash_log(EXCEPTION_POINTERS* info) {
  char directory[MAX_PATH] = {};
  GetTempPathA(MAX_PATH, directory);
  const std::string path = std::string(directory) + "vidz_crash.log";
  FILE* file = nullptr;
  if (fopen_s(&file, path.c_str(), "w") != 0 || !file) return EXCEPTION_CONTINUE_SEARCH;

  std::fprintf(file, "exception 0x%08lX at %p\n", info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress);

  HANDLE process = GetCurrentProcess();
  HANDLE thread = GetCurrentThread();
  SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
  SymInitialize(process, nullptr, TRUE);

  CONTEXT context = *info->ContextRecord;
  STACKFRAME64 frame = {};
  frame.AddrPC.Offset = context.Rip;
  frame.AddrPC.Mode = AddrModeFlat;
  frame.AddrFrame.Offset = context.Rbp;
  frame.AddrFrame.Mode = AddrModeFlat;
  frame.AddrStack.Offset = context.Rsp;
  frame.AddrStack.Mode = AddrModeFlat;

  for (int depth = 0; depth < 48; ++depth) {
    if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &context, nullptr, SymFunctionTableAccess64,
                     SymGetModuleBase64, nullptr) ||
        frame.AddrPC.Offset == 0) {
      break;
    }
    char buffer[sizeof(SYMBOL_INFO) + 256] = {};
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
    symbol->MaxNameLen = 255;
    DWORD64 symbol_offset = 0;
    const char* name = SymFromAddr(process, frame.AddrPC.Offset, &symbol_offset, symbol) ? symbol->Name : "?";

    char module[MAX_PATH] = "?";
    HMODULE handle = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(frame.AddrPC.Offset), &handle)) {
      GetModuleFileNameA(handle, module, MAX_PATH);
    }
    const char* module_name = std::strrchr(module, '\\');
    IMAGEHLP_LINE64 line = {};
    line.SizeOfStruct = sizeof(line);
    DWORD line_offset = 0;
    if (SymGetLineFromAddr64(process, frame.AddrPC.Offset, &line_offset, &line)) {
      std::fprintf(file, "%2d %s!%s (%s:%lu)\n", depth, module_name ? module_name + 1 : module, name, line.FileName, line.LineNumber);
    } else {
      std::fprintf(file, "%2d %s!%s\n", depth, module_name ? module_name + 1 : module, name);
    }
  }
  std::fclose(file);
  return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void install_crash_log() {
  SetUnhandledExceptionFilter(write_crash_log);
}
