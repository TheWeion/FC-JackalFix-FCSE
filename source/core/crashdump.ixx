module;

#include <common.hxx>
#include <DbgHelp.h>
#include <format>

#pragma comment(lib, "dbghelp.lib")

export module crashdump;

import common;
import logging;

static std::filesystem::path DumpFolder()
{
    return GetExeModulePath<std::filesystem::path>() / "CrashDumps";
}

static std::filesystem::path DumpPath()
{
    const auto folder = DumpFolder();
    std::error_code ec;
    std::filesystem::create_directory(folder, ec);

    SYSTEMTIME now{};
    GetLocalTime(&now);
    return folder / std::format("{}.{:04}{:02}{:02}{:02}{:02}{:02}.dmp", GetExeModuleName<std::string>(),
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
}

static bool WriteDump(const std::filesystem::path& path, EXCEPTION_POINTERS* pInfo)
{
    const auto hFile = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
        return false;

    constexpr auto nType = static_cast<MINIDUMP_TYPE>(MiniDumpWithDataSegs | MiniDumpWithHandleData
        | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory);
    MINIDUMP_EXCEPTION_INFORMATION info{ GetCurrentThreadId(), pInfo, FALSE };
    const auto bWritten = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile, nType, &info, nullptr, nullptr);

    CloseHandle(hFile);
    return bWritten != FALSE;
}

static LONG WINAPI OnCrash(EXCEPTION_POINTERS* pInfo)
{
    const auto path = DumpPath();
    const auto bWritten = WriteDump(path, pInfo);

    LogWarn("CrashDump: exception 0x{:08X} at 0x{:08X}, {} CrashDumps\\{}", pInfo->ExceptionRecord->ExceptionCode,
        reinterpret_cast<uintptr_t>(pInfo->ExceptionRecord->ExceptionAddress),
        bWritten ? "dump written to" : "could not write", path.filename().string());

    // As the game's own handler does.
    TerminateProcess(GetCurrentProcess(), pInfo->ExceptionRecord->ExceptionCode);
    return EXCEPTION_CONTINUE_SEARCH;
}

class CrashDump
{
public:
    CrashDump()
    {
        JackalFix::onInitEvent() += []()
        {
            // Ultimate ASI Loader writes the dump itself when the folder is there at launch.
            if (IsUALPresent() && std::filesystem::exists(DumpFolder()))
                return;

            SetUnhandledExceptionFilter(OnCrash);

            // Dunia sets its own later, which closes the game without a dump. xor eax, eax; ret 4
            uint8_t bReturnNull[] = { 0x33, 0xC0, 0xC2, 0x04, 0x00 };
            injector::WriteMemoryRaw(reinterpret_cast<uintptr_t>(&SetUnhandledExceptionFilter), bReturnNull, sizeof(bReturnNull), true);
        };
    }
} CrashDump;
