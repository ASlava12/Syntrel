// Supply a Windows anonymous pipe even when the test runner is a Unix host.
// Keep the writer open and silent until the child reports FileError.TimedOut.
#include <windows.h>
#include <wchar.h>

int wmain(int argc, wchar_t **argv) {
    if (argc != 2) return 10;
    SECURITY_ATTRIBUTES inherit = {sizeof inherit, NULL, TRUE};
    HANDLE input, writer;
    if (!CreatePipe(&input, &writer, &inherit, 0)) return 11;
    if (!SetHandleInformation(writer, HANDLE_FLAG_INHERIT, 0)) return 12;
    STARTUPINFOW start = {0};
    start.cb = sizeof start;
    start.dwFlags = STARTF_USESTDHANDLES;
    start.hStdInput = input;
    start.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    start.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION process;
    wchar_t command[] = L"portable_files.exe";
    if (!CreateProcessW(argv[1], command, NULL, NULL, TRUE, 0, NULL, NULL, &start, &process)) return 13;
    CloseHandle(input);
    CloseHandle(process.hThread);
    DWORD code;
    if (WaitForSingleObject(process.hProcess, 30000) != WAIT_OBJECT_0) {
        TerminateProcess(process.hProcess, 14);
        return 14;
    }
    if (!GetExitCodeProcess(process.hProcess, &code)) return 15;
    CloseHandle(process.hProcess);
    CloseHandle(writer);
    return (int)code;
}
