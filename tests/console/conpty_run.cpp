// conpty_run <program> [input-file]: runs the program in a pseudo console (ConPTY), types the input file's bytes (UTF-8) into it,
// and prints what the console showed, as UTF-8 with the VT control sequences removed; exits with the program's exit code.
// Used by tests/console/console_utf8.cmake: ctest connects programs to pipes, so only this reaches the console path of the stdlib
// (WriteConsoleW / ReadConsoleW in stdlib/io/sys/file@windows.fex). Windows 10 1809 or later.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <string>
#include <thread>
#include <fstream>
#include <sstream>
int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    HANDLE in_read, in_write, out_read, out_write;
    CreatePipe(&in_read, &in_write, nullptr, 0);
    CreatePipe(&out_read, &out_write, nullptr, 0);
    HPCON pc;
    if (FAILED(CreatePseudoConsole({200, 50}, in_read, out_write, 0, &pc))) return 3;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;   // the child must not inherit this runner's redirected handles
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, size);
    InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size);
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, pc, sizeof(pc), nullptr, nullptr);
    std::wstring cmd = L"\"" + std::wstring(argv[1]) + L"\"";
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi)) return 4;
    std::string output;
    std::thread reader([&] { char buf[4096]; DWORD got; while (ReadFile(out_read, buf, sizeof buf, &got, nullptr) && got) output.append(buf, got); });
    if (argc > 2) {
        std::ifstream f(argv[2], std::ios::binary); std::stringstream ss; ss << f.rdbuf(); std::string text = ss.str();
        Sleep(300);
        DWORD w; WriteFile(in_write, text.data(), (DWORD)text.size(), &w, nullptr);
    }
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 99; GetExitCodeProcess(pi.hProcess, &code);
    Sleep(200);
    ClosePseudoConsole(pc);
    CloseHandle(out_write); CloseHandle(in_write);
    reader.join();
    std::string plain;   // drop ESC [ ... final-byte and ESC ] ... BEL sequences
    for (size_t i = 0; i < output.size(); ++i) {
        if (output[i] == '\x1b' && i + 1 < output.size()) {
            if (output[i + 1] == '[') { i += 2; while (i < output.size() && !(output[i] >= 0x40 && output[i] <= 0x7e)) ++i; continue; }
            if (output[i + 1] == ']') { while (i < output.size() && output[i] != '\x07') ++i; continue; }
            ++i; continue;
        }
        plain += output[i];
    }
    fwrite(plain.data(), 1, plain.size(), stdout);
    return (int)code;
}
