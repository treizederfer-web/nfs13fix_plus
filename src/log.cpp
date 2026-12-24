#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace fixlog {
namespace {

char g_path[MAX_PATH];
bool g_enabled = false;
HANDLE g_file = INVALID_HANDLE_VALUE;
SRWLOCK g_lock = SRWLOCK_INIT;

} // namespace

void Init(HMODULE self, bool enabled)
{
    g_enabled = enabled;
    GetModuleFileNameA(self, g_path, MAX_PATH);
    if (char* dot = strrchr(g_path, '.'))
        strcpy_s(dot, g_path + MAX_PATH - dot, ".log");
    DeleteFileA(g_path);
    if (g_enabled) {
        g_file = CreateFileA(g_path, FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
}

void Write(const char* fmt, ...)
{
    if (!g_enabled)
        return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    // Reserve space for the newline; overwrite vsnprintf's terminator when capped.
    if (n > static_cast<int>(sizeof(line)) - 2)
        n = static_cast<int>(sizeof(line)) - 2;
    line[n++] = '\n';
    // Keep one shared append handle: reopening the file for every trace line
    // caused avoidable filesystem and handle-management overhead in hot hooks.
    AcquireSRWLockExclusive(&g_lock);
    if (g_file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(g_file, line, static_cast<DWORD>(n), &written, nullptr);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

} // namespace fixlog
