module;

#include <common.hxx>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <d3d9.h>
#include <d3d10.h>
#include <d3dcompiler.h>
#include <DbgHelp.h>
#include <intrin.h>

#pragma comment(lib, "dbghelp.lib")

export module framecapture;

import common;
import dunia;
import logging;
import settings;
import debug;

// One frame, frame end to frame end: a line per draw, clear and copy in frame.txt with the code that
// made it, each render target saved as the frame moves off it, the finished backbuffer last. Shaders
// are named by a hash of their code, the same in every capture. Textures the draws sample and
// depth are saved as DDS, the vertices and indices the draws read in buffers.bin. state.dmp holds the
// threads and memory the frame ended with.

template<typename T>
static void SafeRelease(T*& ptr)
{
    if (ptr) { ptr->Release(); ptr = nullptr; }
}

static int nCaptureKey = 0;
static std::atomic<bool> bWanted = false; // stays set while no frame ends

static FILE* pLog = nullptr;
static FILE* pBuffers = nullptr;
static std::filesystem::path CaptureDir;
static uint32_t nIndex = 0;
static std::unordered_map<void*, uint64_t> ShaderHashes; // of the shaders this capture saved
static std::unordered_set<void*> SeenObjects; // textures and vertex declarations already described

// Larger side kept at or under this; a 12288 wide shadow atlas is 200 MB as a bitmap.
static constexpr uint32_t nMaxSavedSide = 4096;

// Pixels

enum class Layout
{
    Unknown,
    BGRA8,
    RGBA8,
    BGR10A2,
    RGB10A2,
    RGBA16F,
    RGBA16,
    RGBA32F,
    RG16F,
    R11G11B10F,
    R32F,
    R16F,
    R8,
};

static float HalfToFloat(uint16_t h)
{
    const uint32_t nSign = (h & 0x8000u) << 16;
    const uint32_t nExp = (h >> 10) & 0x1F;
    const uint32_t nMant = h & 0x3FF;
    if (nExp == 0)
        return (nSign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(nMant), -24);

    const uint32_t nBits = nSign | ((nExp == 31 ? 255 : nExp + 112) << 23) | (nMant << 13);
    float f;
    std::memcpy(&f, &nBits, sizeof(f));
    return f;
}

// Packed small floats: 5 bit exponent, no sign.
static float SmallFloat(uint32_t nBits, uint32_t nMantBits)
{
    const uint32_t nExp = nBits >> nMantBits;
    const uint32_t nMant = nBits & ((1u << nMantBits) - 1);
    if (nExp == 0)
        return std::ldexp(static_cast<float>(nMant), -14 - static_cast<int>(nMantBits));
    return std::ldexp(1.0f + static_cast<float>(nMant) / static_cast<float>(1u << nMantBits), static_cast<int>(nExp) - 15);
}

static uint8_t Byte(float f)
{
    return static_cast<uint8_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
}

static uint32_t BytesPerPixel(Layout eLayout)
{
    switch (eLayout)
    {
    case Layout::RGBA16F:
    case Layout::RGBA16:
        return 8;
    case Layout::RGBA32F:
        return 16;
    case Layout::R16F:
        return 2;
    case Layout::R8:
        return 1;
    default:
        return 4;
    }
}

// One texel as BGRA8.
static void ToBgra(Layout eLayout, const uint8_t* p, uint8_t* pOut)
{
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    uint32_t n = 0;
    if (BytesPerPixel(eLayout) >= sizeof(n))
        std::memcpy(&n, p, sizeof(n));

    switch (eLayout)
    {
    case Layout::BGRA8:
        pOut[0] = p[0];
        pOut[1] = p[1];
        pOut[2] = p[2];
        pOut[3] = 255;
        return;
    case Layout::RGBA8:
        pOut[0] = p[2];
        pOut[1] = p[1];
        pOut[2] = p[0];
        pOut[3] = 255;
        return;
    case Layout::BGR10A2:
        b = (n & 0x3FF) / 1023.0f;
        g = ((n >> 10) & 0x3FF) / 1023.0f;
        r = ((n >> 20) & 0x3FF) / 1023.0f;
        break;
    case Layout::RGB10A2:
        r = (n & 0x3FF) / 1023.0f;
        g = ((n >> 10) & 0x3FF) / 1023.0f;
        b = ((n >> 20) & 0x3FF) / 1023.0f;
        break;
    case Layout::RGBA16F:
    {
        const auto* h = reinterpret_cast<const uint16_t*>(p);
        r = HalfToFloat(h[0]);
        g = HalfToFloat(h[1]);
        b = HalfToFloat(h[2]);
        break;
    }
    case Layout::RGBA16:
    {
        const auto* u = reinterpret_cast<const uint16_t*>(p);
        r = u[0] / 65535.0f;
        g = u[1] / 65535.0f;
        b = u[2] / 65535.0f;
        break;
    }
    case Layout::RGBA32F:
    {
        const auto* f = reinterpret_cast<const float*>(p);
        r = f[0];
        g = f[1];
        b = f[2];
        break;
    }
    case Layout::RG16F:
    {
        const auto* h = reinterpret_cast<const uint16_t*>(p);
        r = HalfToFloat(h[0]);
        g = HalfToFloat(h[1]);
        break;
    }
    case Layout::R11G11B10F:
        r = SmallFloat(n & 0x7FF, 6);
        g = SmallFloat((n >> 11) & 0x7FF, 6);
        b = SmallFloat((n >> 22) & 0x3FF, 5);
        break;
    case Layout::R32F:
    {
        float f;
        std::memcpy(&f, p, sizeof(f));
        r = g = b = f;
        break;
    }
    case Layout::R16F:
        r = g = b = HalfToFloat(*reinterpret_cast<const uint16_t*>(p));
        break;
    case Layout::R8:
        r = g = b = p[0] / 255.0f;
        break;
    default:
        break;
    }

    pOut[0] = Byte(b);
    pOut[1] = Byte(g);
    pOut[2] = Byte(r);
    pOut[3] = 255;
}

// 32 bit top down BMP, point sampled when a side is over the cap.
static void WriteBmp(const char* szName, Layout eLayout, const uint8_t* pBits, uint32_t nPitch, uint32_t w, uint32_t h)
{
    const uint32_t nStep = ((std::max)(w, h) + nMaxSavedSide - 1) / nMaxSavedSide;
    const uint32_t nOutW = w / nStep;
    const uint32_t nOutH = h / nStep;
    const uint32_t nBpp = BytesPerPixel(eLayout);

    std::vector<uint8_t> vPixels(static_cast<size_t>(nOutW) * nOutH * 4);
    for (uint32_t y = 0; y < nOutH; y++)
    {
        const auto* pRow = pBits + static_cast<size_t>(y) * nStep * nPitch;
        for (uint32_t x = 0; x < nOutW; x++)
            ToBgra(eLayout, pRow + static_cast<size_t>(x) * nStep * nBpp, &vPixels[(static_cast<size_t>(y) * nOutW + x) * 4]);
    }

    BITMAPFILEHEADER file{};
    BITMAPINFOHEADER info{};
    file.bfType = 0x4D42; // "BM"
    file.bfOffBits = sizeof(file) + sizeof(info);
    file.bfSize = file.bfOffBits + static_cast<DWORD>(vPixels.size());
    info.biSize = sizeof(info);
    info.biWidth = static_cast<LONG>(nOutW);
    info.biHeight = -static_cast<LONG>(nOutH); // top down
    info.biPlanes = 1;
    info.biBitCount = 32;
    info.biSizeImage = static_cast<DWORD>(vPixels.size());

    FILE* f = _wfopen((CaptureDir / (std::string(szName) + ".bmp")).c_str(), L"wb");
    if (!f)
        return;
    fwrite(&file, sizeof(file), 1, f);
    fwrite(&info, sizeof(info), 1, f);
    fwrite(vPixels.data(), 1, vPixels.size(), f);
    fclose(f);
}

// The exponent bits of each channel in a word of a float target.
static std::vector<uint32_t> ExponentMasks(Layout eLayout)
{
    switch (eLayout)
    {
    case Layout::RGBA32F:
    case Layout::R32F:
        return { 0x7F800000 };
    case Layout::RGBA16F:
    case Layout::RG16F:
        return { 0x00007C00, 0x7C000000 };
    case Layout::R16F:
        return { 0x00007C00 };
    case Layout::R11G11B10F:
        return { 0x000007C0, 0x003E0000, 0xF8000000 };
    default:
        return {};
    }
}

// NaN and infinite values have every exponent bit set. No line when there are none.
static void LogNotFinite(Layout eLayout, const uint8_t* pBits, uint32_t nPitch, uint32_t w, uint32_t h)
{
    const auto vMasks = ExponentMasks(eLayout);
    if (vMasks.empty())
        return;

    const uint32_t nBpp = BytesPerPixel(eLayout);
    const uint32_t nWord = (std::min)(nBpp, 4u);
    uint32_t nValues = 0;
    uint32_t nFirstX = 0;
    uint32_t nFirstY = 0;
    for (uint32_t y = 0; y < h; y++)
    {
        const auto* pRow = pBits + static_cast<size_t>(y) * nPitch;
        for (uint32_t nByte = 0; nByte < w * nBpp; nByte += nWord)
        {
            uint32_t n = 0;
            std::memcpy(&n, pRow + nByte, nWord);
            for (const auto nMask : vMasks)
            {
                if ((n & nMask) != nMask)
                    continue;

                if (nValues++ == 0)
                {
                    nFirstX = nByte / nBpp;
                    nFirstY = y;
                }
            }
        }
    }

    if (nValues != 0)
        fprintf(pLog, "     %u values not finite, first at %u %u\n", nValues, nFirstX, nFirstY);
}

// Capture lifetime

static std::filesystem::path MakeFolder(const char* szPrefix)
{
    SYSTEMTIME tm{};
    GetLocalTime(&tm);
    char szName[32];
    snprintf(szName, sizeof(szName), "%s%02u%02u%02u", szPrefix, tm.wHour, tm.wMinute, tm.wSecond);

    std::error_code ec;
    const auto folder = GetThisModulePath() / "captures" / szName;
    std::filesystem::create_directories(folder, ec);
    return folder;
}

static void Start()
{
    CaptureDir = MakeFolder("");
    pLog = _wfopen((CaptureDir / "frame.txt").c_str(), L"w");
    pBuffers = _wfopen((CaptureDir / "buffers.bin").c_str(), L"wb");
    nIndex = 0;
    ShaderHashes.clear();
    SeenObjects.clear();
}

static void Stop()
{
    if (pLog)
        fclose(pLog);
    if (pBuffers)
        fclose(pBuffers);
    pLog = nullptr;
    pBuffers = nullptr;
}

// Every thread's stack and all memory the game can write, opens in WinDbg and Visual Studio.
static void WriteState(const std::filesystem::path& folder)
{
    const auto path = folder / "state.dmp";
    const auto hFile = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
        return;

    constexpr auto nType = static_cast<MINIDUMP_TYPE>(MiniDumpWithDataSegs | MiniDumpWithPrivateReadWriteMemory
        | MiniDumpWithHandleData | MiniDumpWithThreadInfo);
    if (!MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile, nType, nullptr, nullptr, nullptr))
        LogWarn("FrameCapture: state.dmp not written, error 0x{:08X}", GetLastError());

    CloseHandle(hFile);
}

static bool HasFocus()
{
    DWORD nProcess = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &nProcess);
    return nProcess == GetCurrentProcessId();
}

// On its own thread, so the key still works when the game hangs.
static DWORD WINAPI WatchKey(LPVOID)
{
    static constexpr DWORD nInterval = 20;
    bool bLatch = false;
    for (;; Sleep(nInterval))
    {
        const bool bDown = nCaptureKey != 0 && (GetAsyncKeyState(nCaptureKey) & 0x8000) != 0;
        const bool bPressed = bDown && !bLatch;
        bLatch = bDown;
        if (!bPressed || pLog)
            continue;

        // No frame took the last press, so the game hangs. Windows may hold the focus by then.
        if (bWanted)
            WriteState(MakeFolder("hang_"));
        else if (HasFocus())
            bWanted = true;
    }
}

// Frame end, after everything else drawn there: true when this frame end is the capture's last.
static bool UpdateCapture()
{
    if (pLog)
        return true;

    if (bWanted.exchange(false))
        Start();
    return false;
}

static void Finish()
{
    WriteState(CaptureDir);
    Stop();
}

// Calls

static std::mutex LogLock;
static thread_local bool bLoggingCall = false;
static const uintptr_t* pCallStack = nullptr; // the logged call's return address and what is above it

// One call being logged, from any thread. False outside a capture and for the copies a capture makes.
class LoggedCall
{
public:
    explicit LoggedCall(const void* pStack = nullptr)
    {
        if (!pLog || bLoggingCall)
            return;

        lock = std::unique_lock(LogLock);
        bLogged = pLog != nullptr; // another thread may have ended the capture
        bLoggingCall = bLogged;
        pCallStack = static_cast<const uintptr_t*>(pStack);
    }

    ~LoggedCall()
    {
        if (bLogged)
            bLoggingCall = false;
    }

    LoggedCall(const LoggedCall&) = delete;
    LoggedCall& operator=(const LoggedCall&) = delete;

    explicit operator bool() const
    {
        return bLogged;
    }

private:
    std::unique_lock<std::mutex> lock;
    bool bLogged = false;
};

static bool FollowsCall(const uint8_t* pCode)
{
    if (pCode[-5] == 0xE8)
        return true;

    // FF /2 is 2 to 7 bytes long, by addressing mode.
    for (int nLength = 2; nLength <= 7; nLength++)
    {
        if (pCode[-nLength] == 0xFF && (pCode[1 - nLength] & 0x38) == 0x10)
            return true;
    }
    return false;
}

// Ends a call's line with Dunia's return addresses as Ghidra shows them, nearest first. Dunia keeps no
// frame pointers, so the whole stack is searched and an address left by an earlier call can show up.
static void LogCallers()
{
    static constexpr int nMaxCallers = 12;
    static constexpr uintptr_t nGhidraBase = 0x10000000;

    const auto* pBase = reinterpret_cast<const uint8_t*>(hDunia);
    const auto* pDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(pBase);
    const auto* pNt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(pBase + pDos->e_lfanew);
    const auto nBase = reinterpret_cast<uintptr_t>(pBase);
    const auto nCode = nBase + pNt->OptionalHeader.BaseOfCode;
    const auto nCodeEnd = nCode + pNt->OptionalHeader.SizeOfCode;
    const auto* pStackEnd = static_cast<const uintptr_t*>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);

    fprintf(pLog, " | thread %lu", GetCurrentThreadId());
    int nFound = 0;
    for (const auto* p = pCallStack; p < pStackEnd && nFound < nMaxCallers; p++)
    {
        // Past the first bytes, as FollowsCall looks back.
        if (*p < nCode + 7 || *p >= nCodeEnd || !FollowsCall(reinterpret_cast<const uint8_t*>(*p)))
            continue;

        fprintf(pLog, " %08X", static_cast<uint32_t>(*p - nBase + nGhidraBase));
        nFound++;
    }
    fputc('\n', pLog);
}

// Shaders

// Disassembly through the system compiler.
using D3DDisassemble_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**);

static D3DDisassemble_t Disassembler()
{
    static auto pDisassemble = []() -> D3DDisassemble_t
    {
        auto hModule = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!hModule)
            hModule = LoadLibraryW(L"d3dcompiler_43.dll");
        return hModule ? reinterpret_cast<D3DDisassemble_t>(GetProcAddress(hModule, "D3DDisassemble")) : nullptr;
    }();
    return pDisassemble;
}

static void SaveFile(const std::filesystem::path& path, const void* pData, size_t nSize)
{
    if (FILE* f = _wfopen(path.c_str(), L"wb"))
    {
        fwrite(pData, 1, nSize, f);
        fclose(f);
    }
}

// FNV-1a
static uint64_t HashCode(const std::vector<uint8_t>& vCode)
{
    uint64_t nHash = 0xCBF29CE484222325;
    for (const auto nByte : vCode)
        nHash = (nHash ^ nByte) * 0x100000001B3;
    return nHash;
}

// Compiled code and disassembly, named by the hash it returns.
static uint64_t SaveShader(const char* szKind, const std::vector<uint8_t>& vCode)
{
    const auto nHash = HashCode(vCode);
    char szName[32];
    snprintf(szName, sizeof(szName), "%s_%016llx", szKind, nHash);

    std::error_code ec;
    const auto folder = CaptureDir / "shaders";
    std::filesystem::create_directories(folder, ec);
    SaveFile(folder / (std::string(szName) + ".cso"), vCode.data(), vCode.size());

    ID3DBlob* pText = nullptr;
    const auto pDisassemble = Disassembler();
    if (pDisassemble && SUCCEEDED(pDisassemble(vCode.data(), vCode.size(), 0, nullptr, &pText)) && pText)
        SaveFile(folder / (std::string(szName) + ".asm"), pText->GetBufferPointer(), pText->GetBufferSize() - 1);
    SafeRelease(pText);
    return nHash;
}

// Textures

static bool IsBlockCompressed(DXGI_FORMAT eFormat)
{
    return eFormat >= DXGI_FORMAT_BC1_TYPELESS && eFormat <= DXGI_FORMAT_BC5_SNORM;
}

// Bytes in a texel, or in a 4x4 block. Zero for formats that are not saved.
static uint32_t TexelBytes(DXGI_FORMAT eFormat)
{
    switch (eFormat)
    {
    case DXGI_FORMAT_UNKNOWN:
        return 0;
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        return 8;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
        return 16;
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return 2;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
        return 4;
    default:
        break;
    }

    // The other formats are numbered from largest to smallest.
    if (eFormat <= DXGI_FORMAT_R32G32B32A32_SINT)
        return 16;
    if (eFormat <= DXGI_FORMAT_R32G32B32_SINT)
        return 12;
    if (eFormat <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
        return 8;
    if (eFormat <= DXGI_FORMAT_X24_TYPELESS_G8_UINT)
        return 4;
    if (eFormat <= DXGI_FORMAT_R16_SINT)
        return 2;
    return eFormat <= DXGI_FORMAT_A8_UNORM ? 1 : 0;
}

// One level, point sampled when a side is over the cap. False when it is not written.
static bool SaveDds(const std::filesystem::path& path, DXGI_FORMAT eFormat, const uint8_t* pBits, uint32_t nPitch,
                    uint32_t w, uint32_t h)
{
    const uint32_t nBytes = TexelBytes(eFormat);
    if (nBytes == 0)
        return false;

    const bool bBlocks = IsBlockCompressed(eFormat);
    const uint32_t nSide = bBlocks ? 4 : 1;
    const uint32_t nStep = bBlocks ? 1 : ((std::max)(w, h) + nMaxSavedSide - 1) / nMaxSavedSide;
    w /= nStep;
    h /= nStep;
    const uint32_t nColumns = (w + nSide - 1) / nSide;
    const uint32_t nRows = (h + nSide - 1) / nSide;

    uint32_t header[37]{};
    header[0] = 0x20534444; // "DDS "
    header[1] = 124; // header size
    header[2] = 0x1007; // caps, height, width and pixel format are set
    header[3] = h;
    header[4] = w;
    header[19] = 32; // pixel format size
    header[20] = 4; // pixel format is a FourCC
    header[21] = 0x30315844; // "DX10"
    header[27] = 0x1000; // caps, a texture
    header[32] = eFormat;
    header[33] = D3D10_RESOURCE_DIMENSION_TEXTURE2D;
    header[35] = 1; // array size

    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f)
        return false;

    fwrite(header, sizeof(header), 1, f);
    std::vector<uint8_t> vRow(static_cast<size_t>(nColumns) * nBytes);
    for (uint32_t y = 0; y < nRows; y++)
    {
        const auto* pRow = pBits + static_cast<size_t>(y) * nStep * nPitch;
        for (uint32_t x = 0; x < nColumns; x++)
            std::memcpy(&vRow[static_cast<size_t>(x) * nBytes], pRow + static_cast<size_t>(x) * nStep * nBytes, nBytes);
        fwrite(vRow.data(), 1, vRow.size(), f);
    }
    fclose(f);
    return true;
}

// Named by the address frame.txt gives.
static bool SaveTexture(void* pTexture, DXGI_FORMAT eFormat, const uint8_t* pBits, uint32_t nPitch, uint32_t w,
                        uint32_t h)
{
    std::error_code ec;
    const auto folder = CaptureDir / "textures";
    std::filesystem::create_directories(folder, ec);

    char szName[24];
    snprintf(szName, sizeof(szName), "%p.dds", pTexture);
    return SaveDds(folder / szName, eFormat, pBits, nPitch, w, h);
}

// Buffers

// Ends a buffer's line with where its bytes went.
static void AppendBytes(const void* pData, size_t nSize)
{
    if (!pBuffers || nSize == 0)
    {
        fputs(" not saved\n", pLog);
        return;
    }

    fprintf(pLog, ", %zu bytes at %lld in buffers.bin\n", nSize, static_cast<long long>(_ftelli64(pBuffers)));
    fwrite(pData, 1, nSize, pBuffers);
}

struct IndexRange
{
    uint32_t nMin = UINT32_MAX;
    uint32_t nMax = 0;
};

// The vertices a list of indices reaches, strip cuts left out.
static IndexRange RangeOf(const std::vector<uint8_t>& vIndices, uint32_t nIndexSize)
{
    const uint32_t nCut = nIndexSize == 2 ? 0xFFFF : UINT32_MAX;
    IndexRange range;
    for (size_t i = 0; i + nIndexSize <= vIndices.size(); i += nIndexSize)
    {
        uint32_t n = 0;
        std::memcpy(&n, &vIndices[i], nIndexSize);
        if (n == nCut)
            continue;

        range.nMin = (std::min)(range.nMin, n);
        range.nMax = (std::max)(range.nMax, n);
    }
    return range;
}

// Direct3D 9

namespace dx9
{

static IDirect3DSurface9* pLastTarget = nullptr;

static Layout LayoutOf(D3DFORMAT eFormat)
{
    switch (eFormat)
    {
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
        return Layout::BGRA8;
    case D3DFMT_A8B8G8R8:
    case D3DFMT_X8B8G8R8:
        return Layout::RGBA8;
    case D3DFMT_A2R10G10B10:
        return Layout::BGR10A2;
    case D3DFMT_A2B10G10R10:
        return Layout::RGB10A2;
    case D3DFMT_A16B16G16R16F:
        return Layout::RGBA16F;
    case D3DFMT_A16B16G16R16:
        return Layout::RGBA16;
    case D3DFMT_A32B32G32R32F:
        return Layout::RGBA32F;
    case D3DFMT_G16R16F:
        return Layout::RG16F;
    case D3DFMT_R32F:
        return Layout::R32F;
    case D3DFMT_R16F:
        return Layout::R16F;
    case D3DFMT_L8:
    case D3DFMT_A8:
        return Layout::R8;
    default:
        return Layout::Unknown;
    }
}

static void SaveSurface(IDirect3DDevice9* pDevice, IDirect3DSurface9* pSurface, const char* szName)
{
    D3DSURFACE_DESC desc{};
    pSurface->GetDesc(&desc);

    const auto eLayout = LayoutOf(desc.Format);
    if (eLayout == Layout::Unknown)
    {
        fprintf(pLog, "     %s not saved, format %u\n", szName, desc.Format);
        return;
    }

    // GetRenderTargetData wants a single sample source.
    IDirect3DSurface9* pResolved = nullptr;
    auto* pSource = pSurface;
    if (desc.MultiSampleType != D3DMULTISAMPLE_NONE)
    {
        if (FAILED(pDevice->CreateRenderTarget(desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE,
                                               &pResolved, nullptr))
            || FAILED(pDevice->StretchRect(pSurface, nullptr, pResolved, nullptr, D3DTEXF_NONE)))
        {
            SafeRelease(pResolved);
            return;
        }
        pSource = pResolved;
    }

    IDirect3DSurface9* pSystem = nullptr;
    D3DLOCKED_RECT locked{};
    if (SUCCEEDED(pDevice->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM,
                                                       &pSystem, nullptr))
        && SUCCEEDED(pDevice->GetRenderTargetData(pSource, pSystem))
        && SUCCEEDED(pSystem->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
    {
        const auto* pBits = static_cast<const uint8_t*>(locked.pBits);
        WriteBmp(szName, eLayout, pBits, locked.Pitch, desc.Width, desc.Height);
        LogNotFinite(eLayout, pBits, locked.Pitch, desc.Width, desc.Height);
        pSystem->UnlockRect();
    }

    SafeRelease(pSystem);
    SafeRelease(pResolved);
}

// The frame moves to another target: save the one it leaves.
static void StepTarget(IDirect3DDevice9* pDevice, IDirect3DSurface9* pTarget)
{
    if (pTarget == pLastTarget)
        return;

    if (pLastTarget)
    {
        char szName[48];
        snprintf(szName, sizeof(szName), "%04u_%p", nIndex, static_cast<void*>(pLastTarget));
        SaveSurface(pDevice, pLastTarget, szName);
        pLastTarget->Release();
    }

    pLastTarget = pTarget;
    if (pLastTarget)
        pLastTarget->AddRef();
}

// Zero when there is no shader or its code cannot be read.
template<typename Shader>
static uint64_t ShaderHash(const char* szKind, Shader* pShader)
{
    if (!pShader)
        return 0;

    const auto [entry, bNew] = ShaderHashes.try_emplace(pShader, 0);
    UINT nSize = 0;
    if (!bNew || FAILED(pShader->GetFunction(nullptr, &nSize)))
        return entry->second;

    std::vector<uint8_t> vCode(nSize);
    if (SUCCEEDED(pShader->GetFunction(vCode.data(), &nSize)))
        entry->second = SaveShader(szKind, vCode);
    return entry->second;
}

static DXGI_FORMAT TextureFormat(D3DFORMAT eFormat)
{
    switch (static_cast<DWORD>(eFormat))
    {
    case D3DFMT_DXT1: return DXGI_FORMAT_BC1_UNORM;
    case D3DFMT_DXT2:
    case D3DFMT_DXT3: return DXGI_FORMAT_BC2_UNORM;
    case D3DFMT_DXT4:
    case D3DFMT_DXT5: return DXGI_FORMAT_BC3_UNORM;
    case MAKEFOURCC('A', 'T', 'I', '1'): return DXGI_FORMAT_BC4_UNORM;
    case MAKEFOURCC('A', 'T', 'I', '2'): return DXGI_FORMAT_BC5_UNORM;
    case D3DFMT_A8R8G8B8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case D3DFMT_X8R8G8B8: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case D3DFMT_A8B8G8R8:
    case D3DFMT_X8B8G8R8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case D3DFMT_Q8W8V8U8: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case D3DFMT_R5G6B5: return DXGI_FORMAT_B5G6R5_UNORM;
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5: return DXGI_FORMAT_B5G5R5A1_UNORM;
    case D3DFMT_A4R4G4B4: return DXGI_FORMAT_B4G4R4A4_UNORM;
    case D3DFMT_L8: return DXGI_FORMAT_R8_UNORM;
    case D3DFMT_A8: return DXGI_FORMAT_A8_UNORM;
    case D3DFMT_A8L8: return DXGI_FORMAT_R8G8_UNORM;
    case D3DFMT_V8U8: return DXGI_FORMAT_R8G8_SNORM;
    case D3DFMT_L16: return DXGI_FORMAT_R16_UNORM;
    case D3DFMT_G16R16: return DXGI_FORMAT_R16G16_UNORM;
    case D3DFMT_A2B10G10R10: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case D3DFMT_A16B16G16R16: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case D3DFMT_R16F: return DXGI_FORMAT_R16_FLOAT;
    case D3DFMT_G16R16F: return DXGI_FORMAT_R16G16_FLOAT;
    case D3DFMT_A16B16G16R16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case D3DFMT_R32F: return DXGI_FORMAT_R32_FLOAT;
    case D3DFMT_A32B32G32R32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// A texture the first time a capture samples it, a cube map by its first face. Targets are saved on
// their own, under the surface address given here.
static void LogTexture(IDirect3DBaseTexture9* pTexture)
{
    if (!pTexture || !SeenObjects.insert(pTexture).second)
        return;

    IDirect3DSurface9* pSurface = nullptr;
    if (pTexture->GetType() == D3DRTYPE_TEXTURE)
        static_cast<IDirect3DTexture9*>(pTexture)->GetSurfaceLevel(0, &pSurface);
    else if (pTexture->GetType() == D3DRTYPE_CUBETEXTURE)
        static_cast<IDirect3DCubeTexture9*>(pTexture)->GetCubeMapSurface(D3DCUBEMAP_FACE_POSITIVE_X, 0, &pSurface);

    if (!pSurface)
    {
        fprintf(pLog, "     texture %p not saved, a volume\n", static_cast<void*>(pTexture));
        return;
    }

    D3DSURFACE_DESC desc{};
    pSurface->GetDesc(&desc);
    fprintf(pLog, "     texture %p %ux%u fmt %u", static_cast<void*>(pTexture), desc.Width, desc.Height, desc.Format);

    // Dunia keeps its own textures in the managed pool, which can be locked. A default one cannot.
    D3DLOCKED_RECT locked{};
    if (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))
    {
        fprintf(pLog, " target %p\n", static_cast<void*>(pSurface));
    }
    else if (SUCCEEDED(pSurface->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
    {
        const bool bSaved = SaveTexture(pTexture, TextureFormat(desc.Format), static_cast<const uint8_t*>(locked.pBits),
                                        locked.Pitch, desc.Width, desc.Height);
        pSurface->UnlockRect();
        fputs(bSaved ? "\n" : " not saved\n", pLog);
    }
    else
    {
        fprintf(pLog, " not saved, pool %u\n", desc.Pool);
    }
    pSurface->Release();
}

static void LogDraw(IDirect3DDevice9* pDevice, const char* szKind, uint32_t nPrim, uint32_t nCount)
{
    IDirect3DSurface9* pTarget = nullptr;
    IDirect3DSurface9* pDepth = nullptr;
    IDirect3DVertexShader9* pVertex = nullptr;
    IDirect3DPixelShader9* pPixel = nullptr;
    pDevice->GetRenderTarget(0, &pTarget);
    pDevice->GetDepthStencilSurface(&pDepth);
    pDevice->GetVertexShader(&pVertex);
    pDevice->GetPixelShader(&pPixel);

    StepTarget(pDevice, pTarget);

    D3DSURFACE_DESC desc{};
    if (pTarget)
        pTarget->GetDesc(&desc);

    fprintf(pLog, "%04u %s prim %u count %u rt %p %ux%u fmt %u ds %p", nIndex++, szKind, nPrim, nCount,
            static_cast<void*>(pTarget), desc.Width, desc.Height, desc.Format, static_cast<void*>(pDepth));
    fprintf(pLog, " vs %p %016llx ps %p %016llx", static_cast<void*>(pVertex), ShaderHash("vs", pVertex),
            static_cast<void*>(pPixel), ShaderHash("ps", pPixel));

    D3DVIEWPORT9 viewport{};
    pDevice->GetViewport(&viewport);
    fprintf(pLog, " viewport %lu %lu %lu %lu z %g %g", viewport.X, viewport.Y, viewport.Width, viewport.Height,
            viewport.MinZ, viewport.MaxZ);

    static constexpr DWORD nPixelSamplers = 16;
    static constexpr DWORD nVertexSamplers = 4;
    IDirect3DBaseTexture9* pTextures[nPixelSamplers + nVertexSamplers]{};
    for (DWORD i = 0; i < nPixelSamplers; i++)
    {
        pDevice->GetTexture(i, &pTextures[i]);
        if (pTextures[i])
            fprintf(pLog, " t%lu %p", i, static_cast<void*>(pTextures[i]));
    }
    for (DWORD i = 0; i < nVertexSamplers; i++)
    {
        auto*& pTexture = pTextures[nPixelSamplers + i];
        pDevice->GetTexture(D3DVERTEXTEXTURESAMPLER0 + i, &pTexture);
        if (pTexture)
            fprintf(pLog, " vt%lu %p", i, static_cast<void*>(pTexture));
    }
    LogCallers();

    for (auto*& pTexture : pTextures)
    {
        LogTexture(pTexture);
        SafeRelease(pTexture);
    }
    SafeRelease(pPixel);
    SafeRelease(pVertex);
    SafeRelease(pDepth);
    SafeRelease(pTarget);
}

// What a draw reads. The user pointers are set only by the UP draws, the indices only by indexed ones.
struct DrawRange
{
    INT nFirstVertex;
    UINT nVertices;
    UINT nFirstIndex;
    UINT nIndices;
    const void* pUserVertices;
    UINT nUserStride;
    const void* pUserIndices;
    D3DFORMAT eUserIndexFormat;
};

static UINT VertexCount(D3DPRIMITIVETYPE ePrim, UINT nCount)
{
    switch (ePrim)
    {
    case D3DPT_LINELIST:
        return nCount * 2;
    case D3DPT_LINESTRIP:
        return nCount + 1;
    case D3DPT_TRIANGLELIST:
        return nCount * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN:
        return nCount + 2;
    default:
        return nCount;
    }
}

static uint32_t IndexSize(D3DFORMAT eFormat)
{
    return eFormat == D3DFMT_INDEX32 ? 4 : 2;
}

// Part of a vertex or index buffer, clamped to its size.
template<typename Buffer, typename Desc>
static void SaveRange(Buffer* pBuffer, const Desc& desc, uint64_t nFirst, uint64_t nSize)
{
    nFirst = (std::min<uint64_t>)(nFirst, desc.Size);
    nSize = (std::min<uint64_t>)(nSize, desc.Size - nFirst);

    // Dunia's dynamic buffers are write only. They refuse a read only lock and may not read back right.
    const bool bWriteOnly = (desc.Usage & D3DUSAGE_WRITEONLY) != 0;
    if (bWriteOnly)
        fputs(" write only", pLog);

    void* pData = nullptr;
    const DWORD nFlags = bWriteOnly ? 0 : D3DLOCK_READONLY;
    if (nSize == 0 || FAILED(pBuffer->Lock(static_cast<UINT>(nFirst), static_cast<UINT>(nSize), &pData, nFlags)))
    {
        fputs(" not saved\n", pLog);
        return;
    }
    AppendBytes(pData, static_cast<size_t>(nSize));
    pBuffer->Unlock();
}

// Where each vertex element sits, the first time a capture draws with the declaration.
static void LogDeclaration(IDirect3DDevice9* pDevice)
{
    IDirect3DVertexDeclaration9* pDeclaration = nullptr;
    pDevice->GetVertexDeclaration(&pDeclaration);
    if (!pDeclaration)
        return;

    fprintf(pLog, "     declaration %p", static_cast<void*>(pDeclaration));
    D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1]{};
    UINT nElements = 0;
    if (SeenObjects.insert(pDeclaration).second && SUCCEEDED(pDeclaration->GetDeclaration(elements, &nElements)))
    {
        // The last element only marks the end.
        for (UINT i = 0; i + 1 < nElements; i++)
        {
            const auto& element = elements[i];
            fprintf(pLog, ", usage %u.%u stream %u offset %u type %u", element.Usage, element.UsageIndex,
                    element.Stream, element.Offset, element.Type);
        }
    }
    fputc('\n', pLog);
    pDeclaration->Release();
}

static void LogUserBuffers(const DrawRange& range)
{
    const auto* pVertices = static_cast<const uint8_t*>(range.pUserVertices);
    fprintf(pLog, "     vertices from %d stride %u", range.nFirstVertex, range.nUserStride);
    AppendBytes(pVertices + static_cast<size_t>(range.nFirstVertex) * range.nUserStride,
                static_cast<size_t>(range.nVertices) * range.nUserStride);
    if (!range.pUserIndices)
        return;

    const uint32_t nIndexSize = IndexSize(range.eUserIndexFormat);
    fprintf(pLog, "     indices %u bit", nIndexSize * 8);
    AppendBytes(range.pUserIndices, static_cast<size_t>(range.nIndices) * nIndexSize);
}

static void LogIndices(IDirect3DDevice9* pDevice, const DrawRange& range)
{
    IDirect3DIndexBuffer9* pIndices = nullptr;
    pDevice->GetIndices(&pIndices);
    if (!pIndices)
        return;

    D3DINDEXBUFFER_DESC desc{};
    pIndices->GetDesc(&desc);
    const uint32_t nIndexSize = IndexSize(desc.Format);
    fprintf(pLog, "     indices %p from %u %u bit", static_cast<void*>(pIndices), range.nFirstIndex, nIndexSize * 8);
    SaveRange(pIndices, desc, static_cast<uint64_t>(range.nFirstIndex) * nIndexSize,
              static_cast<uint64_t>(range.nIndices) * nIndexSize);
    pIndices->Release();
}

static void LogStreams(IDirect3DDevice9* pDevice, const DrawRange& range)
{
    // Stream 0 holds the instance count when a draw is instanced.
    static constexpr UINT nCountMask = 0x3FFFFFFF;
    UINT nFrequency = 1;
    pDevice->GetStreamSourceFreq(0, &nFrequency);
    const UINT nInstances = (nFrequency & D3DSTREAMSOURCE_INDEXEDDATA) ? nFrequency & nCountMask : 1;

    static constexpr UINT nMaxStreams = 16;
    for (UINT i = 0; i < nMaxStreams; i++)
    {
        IDirect3DVertexBuffer9* pVertices = nullptr;
        UINT nOffset = 0;
        UINT nStride = 0;
        pDevice->GetStreamSource(i, &pVertices, &nOffset, &nStride);
        if (pVertices && nStride)
        {
            pDevice->GetStreamSourceFreq(i, &nFrequency);
            const bool bInstances = (nFrequency & D3DSTREAMSOURCE_INSTANCEDATA) != 0;
            const uint64_t nFirst = bInstances ? 0 : (std::max)(range.nFirstVertex, 0);
            const uint64_t nCount = bInstances ? nInstances : range.nVertices;

            D3DVERTEXBUFFER_DESC desc{};
            pVertices->GetDesc(&desc);
            fprintf(pLog, "     stream %u %p %s from %llu stride %u", i, static_cast<void*>(pVertices),
                    bInstances ? "instances" : "vertices", nFirst, nStride);
            SaveRange(pVertices, desc, nOffset + nFirst * nStride, nCount * nStride);
        }
        SafeRelease(pVertices);
    }
}

static void LogBuffers(IDirect3DDevice9* pDevice, const DrawRange& range)
{
    LogDeclaration(pDevice);
    if (range.pUserVertices)
    {
        LogUserBuffers(range);
        return;
    }

    if (range.nIndices)
        LogIndices(pDevice, range);
    LogStreams(pDevice, range);
}

struct CountedDraw
{
    uint32_t nDraw;
    IDirect3DQuery9* pQuery;
};
static std::vector<CountedDraw> CountedDraws;

// Logs a draw and makes it, counting the samples it passes.
template<typename Call>
static HRESULT LoggedDraw(IDirect3DDevice9* pDevice, const void* pStack, const char* szKind, uint32_t nPrim,
                          uint32_t nCount, const DrawRange& range, Call draw)
{
    const LoggedCall call(pStack);
    if (!call)
        return draw();

    CountedDraw counted{ nIndex, nullptr };
    LogDraw(pDevice, szKind, nPrim, nCount);
    LogBuffers(pDevice, range);
    if (SUCCEEDED(pDevice->CreateQuery(D3DQUERYTYPE_OCCLUSION, &counted.pQuery)))
        counted.pQuery->Issue(D3DISSUE_BEGIN);

    const HRESULT hr = draw();
    if (FAILED(hr))
        fprintf(pLog, "     refused, error 0x%08lX\n", hr);

    if (counted.pQuery)
    {
        counted.pQuery->Issue(D3DISSUE_END);
        CountedDraws.push_back(counted);
    }
    return hr;
}

static void LogCounts()
{
    fprintf(pLog, "samples each draw passed\n");
    for (auto& [nDraw, pQuery] : CountedDraws)
    {
        DWORD nPassed = 0;
        HRESULT hr;
        while ((hr = pQuery->GetData(&nPassed, sizeof(nPassed), D3DGETDATA_FLUSH)) == S_FALSE)
            SwitchToThread();
        if (hr == S_OK)
            fprintf(pLog, "%04u passed %lu\n", nDraw, nPassed);
        SafeRelease(pQuery);
    }
    CountedDraws.clear();
}

// What a D3D9 Reset would fail over.
static void ReleaseHeld()
{
    SafeRelease(pLastTarget);
    for (auto& counted : CountedDraws)
        SafeRelease(counted.pQuery);
    CountedDraws.clear();
}

static void LogCopy(const char* szKind, IDirect3DSurface9* pSource, IDirect3DSurface9* pDest)
{
    D3DSURFACE_DESC source{};
    D3DSURFACE_DESC dest{};
    if (pSource)
        pSource->GetDesc(&source);
    if (pDest)
        pDest->GetDesc(&dest);

    fprintf(pLog, "%04u %s %p %ux%u fmt %u to %p %ux%u fmt %u", nIndex++, szKind, static_cast<void*>(pSource),
            source.Width, source.Height, source.Format, static_cast<void*>(pDest), dest.Width, dest.Height, dest.Format);
    LogCallers();
}

// IDirect3DDevice9 vtable slots.
static constexpr size_t nGetRenderTargetDataSlot = 32;
static constexpr size_t nStretchRectSlot = 34;
static constexpr size_t nClearSlot = 43;
static constexpr size_t nDrawPrimitiveSlot = 81;
static constexpr size_t nDrawIndexedPrimitiveSlot = 82;
static constexpr size_t nDrawPrimitiveUPSlot = 83;
static constexpr size_t nDrawIndexedPrimitiveUPSlot = 84;

static SafetyHookInline GetRenderTargetDataHook{};
static SafetyHookInline StretchRectHook{};
static SafetyHookInline ClearHook{};
static SafetyHookInline DrawPrimitiveHook{};
static SafetyHookInline DrawIndexedPrimitiveHook{};
static SafetyHookInline DrawPrimitiveUPHook{};
static SafetyHookInline DrawIndexedPrimitiveUPHook{};

static HRESULT __stdcall GetRenderTargetData(IDirect3DDevice9* pDevice, IDirect3DSurface9* pSource,
                                             IDirect3DSurface9* pDest)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
        LogCopy("cpu reads", pSource, pDest);
    return GetRenderTargetDataHook.stdcall<HRESULT>(pDevice, pSource, pDest);
}

static HRESULT __stdcall StretchRect(IDirect3DDevice9* pDevice, IDirect3DSurface9* pSource, const RECT* pSourceRect,
                                     IDirect3DSurface9* pDest, const RECT* pDestRect, D3DTEXTUREFILTERTYPE eFilter)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
        LogCopy("stretch", pSource, pDest);
    return StretchRectHook.stdcall<HRESULT>(pDevice, pSource, pSourceRect, pDest, pDestRect, eFilter);
}

static HRESULT __stdcall Clear(IDirect3DDevice9* pDevice, DWORD nCount, const D3DRECT* pRects, DWORD nFlags,
                               D3DCOLOR nColor, float fZ, DWORD nStencil)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
        LogDraw(pDevice, "clear", nFlags, nColor);
    return ClearHook.stdcall<HRESULT>(pDevice, nCount, pRects, nFlags, nColor, fZ, nStencil);
}

static HRESULT __stdcall DrawPrimitive(IDirect3DDevice9* pDevice, D3DPRIMITIVETYPE ePrim, UINT nStart, UINT nCount)
{
    const DrawRange range{ static_cast<INT>(nStart), VertexCount(ePrim, nCount) };
    return LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw", ePrim, nCount, range, [&]()
    {
        return DrawPrimitiveHook.stdcall<HRESULT>(pDevice, ePrim, nStart, nCount);
    });
}

static HRESULT __stdcall DrawIndexedPrimitive(IDirect3DDevice9* pDevice, D3DPRIMITIVETYPE ePrim, INT nBase,
                                              UINT nMin, UINT nVertices, UINT nStart, UINT nCount)
{
    const DrawRange range{ nBase + static_cast<INT>(nMin), nVertices, nStart, VertexCount(ePrim, nCount) };
    return LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw indexed", ePrim, nCount, range, [&]()
    {
        return DrawIndexedPrimitiveHook.stdcall<HRESULT>(pDevice, ePrim, nBase, nMin, nVertices, nStart, nCount);
    });
}

static HRESULT __stdcall DrawPrimitiveUP(IDirect3DDevice9* pDevice, D3DPRIMITIVETYPE ePrim, UINT nCount,
                                         const void* pData, UINT nStride)
{
    const DrawRange range{ 0, VertexCount(ePrim, nCount), 0, 0, pData, nStride };
    return LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw up", ePrim, nCount, range, [&]()
    {
        return DrawPrimitiveUPHook.stdcall<HRESULT>(pDevice, ePrim, nCount, pData, nStride);
    });
}

static HRESULT __stdcall DrawIndexedPrimitiveUP(IDirect3DDevice9* pDevice, D3DPRIMITIVETYPE ePrim, UINT nMin,
                                                UINT nVertices, UINT nCount, const void* pIndices,
                                                D3DFORMAT eIndexFormat, const void* pData, UINT nStride)
{
    const DrawRange range{ static_cast<INT>(nMin), nVertices, 0, VertexCount(ePrim, nCount), pData, nStride, pIndices,
                           eIndexFormat };
    return LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw indexed up", ePrim, nCount, range, [&]()
    {
        return DrawIndexedPrimitiveUPHook.stdcall<HRESULT>(pDevice, ePrim, nMin, nVertices, nCount, pIndices,
                                                           eIndexFormat, pData, nStride);
    });
}

static void Install(IDirect3DDevice9* pDevice)
{
    auto** ppVTable = *reinterpret_cast<void***>(pDevice);
    GetRenderTargetDataHook = safetyhook::create_inline(ppVTable[nGetRenderTargetDataSlot], GetRenderTargetData);
    StretchRectHook = safetyhook::create_inline(ppVTable[nStretchRectSlot], StretchRect);
    ClearHook = safetyhook::create_inline(ppVTable[nClearSlot], Clear);
    DrawPrimitiveHook = safetyhook::create_inline(ppVTable[nDrawPrimitiveSlot], DrawPrimitive);
    DrawIndexedPrimitiveHook = safetyhook::create_inline(ppVTable[nDrawIndexedPrimitiveSlot], DrawIndexedPrimitive);
    DrawPrimitiveUPHook = safetyhook::create_inline(ppVTable[nDrawPrimitiveUPSlot], DrawPrimitiveUP);
    DrawIndexedPrimitiveUPHook = safetyhook::create_inline(ppVTable[nDrawIndexedPrimitiveUPSlot],
                                                           DrawIndexedPrimitiveUP);
}

static void FrameEnd(IDirect3DDevice9* pDevice)
{
    static bool bInstalled = false;
    if (!std::exchange(bInstalled, true))
        Install(pDevice);

    if (!UpdateCapture())
        return;

    const LoggedCall call;
    IDirect3DSurface9* pBackBuffer = nullptr;
    if (SUCCEEDED(pDevice->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &pBackBuffer)) && pBackBuffer)
    {
        StepTarget(pDevice, nullptr);
        SaveSurface(pDevice, pBackBuffer, "final");
        pBackBuffer->Release();
    }
    LogCounts();
    Finish();
}

}

// Direct3D 10

namespace dx10
{

static ID3D10Resource* pLastTarget = nullptr;
static ID3D10DepthStencilView* pLastDepth = nullptr;

static Layout LayoutOf(DXGI_FORMAT eFormat)
{
    switch (eFormat)
    {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
        return Layout::BGRA8;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return Layout::RGBA8;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return Layout::RGB10A2;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return Layout::RGBA16F;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return Layout::RGBA16;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return Layout::RGBA32F;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_TYPELESS:
        return Layout::RG16F;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return Layout::R11G11B10F;
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
        return Layout::R32F;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_TYPELESS:
        return Layout::R16F;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_A8_UNORM:
        return Layout::R8;
    default:
        return Layout::Unknown;
    }
}

// ResolveSubresource wants a typed format.
static DXGI_FORMAT TypedOf(DXGI_FORMAT eFormat)
{
    switch (eFormat)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
    default: return eFormat;
    }
}

// The top level of a slice, where the cpu can read it.
static ID3D10Texture2D* StagingCopy(ID3D10Device* pDevice, ID3D10Texture2D* pSource, UINT nSlice = 0)
{
    D3D10_TEXTURE2D_DESC desc{};
    pSource->GetDesc(&desc);
    const UINT nSubresource = nSlice * desc.MipLevels;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Usage = D3D10_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    ID3D10Texture2D* pStaging = nullptr;
    if (SUCCEEDED(pDevice->CreateTexture2D(&desc, nullptr, &pStaging)))
        pDevice->CopySubresourceRegion(pStaging, 0, 0, 0, 0, pSource, nSubresource, nullptr);
    return pStaging;
}

static void SaveResource(ID3D10Device* pDevice, ID3D10Resource* pResource, const char* szName)
{
    ID3D10Texture2D* pTexture = nullptr;
    if (FAILED(pResource->QueryInterface(__uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&pTexture))))
        return;

    D3D10_TEXTURE2D_DESC desc{};
    pTexture->GetDesc(&desc);

    const auto eLayout = LayoutOf(desc.Format);
    if (eLayout == Layout::Unknown)
    {
        fprintf(pLog, "     %s not saved, format %u\n", szName, desc.Format);
        SafeRelease(pTexture);
        return;
    }

    // Single sample first, then a staging copy to map.
    ID3D10Texture2D* pResolved = nullptr;
    ID3D10Texture2D* pSource = pTexture;
    if (desc.SampleDesc.Count > 1)
    {
        D3D10_TEXTURE2D_DESC resolved = desc;
        resolved.MipLevels = 1;
        resolved.ArraySize = 1;
        resolved.SampleDesc = { 1, 0 };
        resolved.MiscFlags = 0;
        resolved.Format = TypedOf(desc.Format);
        resolved.Usage = D3D10_USAGE_DEFAULT;
        resolved.BindFlags = 0;
        resolved.CPUAccessFlags = 0;
        if (FAILED(pDevice->CreateTexture2D(&resolved, nullptr, &pResolved)))
        {
            SafeRelease(pTexture);
            return;
        }
        pDevice->ResolveSubresource(pResolved, 0, pTexture, 0, resolved.Format);
        pSource = pResolved;
    }

    ID3D10Texture2D* pStaging = StagingCopy(pDevice, pSource);
    D3D10_MAPPED_TEXTURE2D mapped{};
    if (pStaging && SUCCEEDED(pStaging->Map(0, D3D10_MAP_READ, 0, &mapped)))
    {
        const auto* pBits = static_cast<const uint8_t*>(mapped.pData);
        WriteBmp(szName, eLayout, pBits, mapped.RowPitch, desc.Width, desc.Height);
        LogNotFinite(eLayout, pBits, mapped.RowPitch, desc.Width, desc.Height);
        pStaging->Unmap(0);
    }

    SafeRelease(pStaging);
    SafeRelease(pResolved);
    SafeRelease(pTexture);
}

static void StepTarget(ID3D10Device* pDevice, ID3D10Resource* pTarget)
{
    if (pTarget == pLastTarget)
        return;

    if (pLastTarget)
    {
        char szName[48];
        snprintf(szName, sizeof(szName), "%04u_%p", nIndex, static_cast<void*>(pLastTarget));
        SaveResource(pDevice, pLastTarget, szName);
        pLastTarget->Release();
    }

    pLastTarget = pTarget;
    if (pLastTarget)
        pLastTarget->AddRef();
}

// The depth half of a depth stencil format.
static DXGI_FORMAT DepthFormat(DXGI_FORMAT eFormat)
{
    switch (eFormat)
    {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// As a DDS, since depth needs more than a bitmap's 8 bits.
static void SaveDepth(ID3D10Device* pDevice, ID3D10DepthStencilView* pView)
{
    ID3D10Resource* pResource = nullptr;
    ID3D10Texture2D* pTexture = nullptr;
    pView->GetResource(&pResource);
    pResource->QueryInterface(__uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&pTexture));
    pResource->Release();
    if (!pTexture)
        return;

    D3D10_DEPTH_STENCIL_VIEW_DESC view{};
    D3D10_TEXTURE2D_DESC desc{};
    pView->GetDesc(&view);
    pTexture->GetDesc(&desc);

    char szName[48];
    snprintf(szName, sizeof(szName), "%04u_depth_%p.dds", nIndex, static_cast<void*>(pView));

    // A multisampled one cannot be copied out or resolved.
    bool bSaved = false;
    if (desc.SampleDesc.Count == 1)
    {
        const bool bArray = view.ViewDimension == D3D10_DSV_DIMENSION_TEXTURE2DARRAY;
        ID3D10Texture2D* pStaging = StagingCopy(pDevice, pTexture, bArray ? view.Texture2DArray.FirstArraySlice : 0);
        D3D10_MAPPED_TEXTURE2D mapped{};
        if (pStaging && SUCCEEDED(pStaging->Map(0, D3D10_MAP_READ, 0, &mapped)))
        {
            bSaved = SaveDds(CaptureDir / szName, DepthFormat(desc.Format), static_cast<const uint8_t*>(mapped.pData),
                             mapped.RowPitch, desc.Width, desc.Height);
            pStaging->Unmap(0);
        }
        SafeRelease(pStaging);
    }
    if (!bSaved)
        fprintf(pLog, "     %s not saved, format %u samples %u\n", szName, desc.Format, desc.SampleDesc.Count);
    pTexture->Release();
}

// The frame moves to another depth buffer: save the one it leaves.
static void StepDepth(ID3D10Device* pDevice, ID3D10DepthStencilView* pDepth)
{
    if (pDepth == pLastDepth)
        return;

    if (pLastDepth)
    {
        SaveDepth(pDevice, pLastDepth);
        pLastDepth->Release();
    }

    pLastDepth = pDepth;
    if (pLastDepth)
        pLastDepth->AddRef();
}

// First vec4 of the pixel shader's slot 0 buffer; for the alpha tested materials that is AlphaValues.
static void LogPixelConstants(ID3D10Device* pDevice)
{
    ID3D10Buffer* pBuffer = nullptr;
    pDevice->PSGetConstantBuffers(0, 1, &pBuffer);
    if (!pBuffer)
        return;

    D3D10_BUFFER_DESC desc{};
    desc.ByteWidth = 16;
    desc.Usage = D3D10_USAGE_STAGING;
    desc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;

    ID3D10Buffer* pStaging = nullptr;
    if (SUCCEEDED(pDevice->CreateBuffer(&desc, nullptr, &pStaging)))
    {
        D3D10_BOX box{ 0, 0, 0, 16, 1, 1 };
        pDevice->CopySubresourceRegion(pStaging, 0, 0, 0, 0, pBuffer, 0, &box);
        float* pValues = nullptr;
        if (SUCCEEDED(pStaging->Map(D3D10_MAP_READ, 0, reinterpret_cast<void**>(&pValues))))
        {
            fprintf(pLog, " cb0 %.3f %.3f %.3f %.3f", pValues[0], pValues[1], pValues[2], pValues[3]);
            pStaging->Unmap();
        }
    }

    SafeRelease(pStaging);
    SafeRelease(pBuffer);
}

// Grass vertex $Globals (368 bytes) registers 5 to 17: slice index, mask, texel scale, single slice matrices, fades.
static void LogSliceConstants(ID3D10Device* pDevice)
{
    static constexpr UINT nGrassGlobalsSize = 368;
    static constexpr UINT nFirst = 5 * 16;
    static constexpr UINT nBytes = 13 * 16;

    ID3D10Buffer* pBuffer = nullptr;
    pDevice->VSGetConstantBuffers(0, 1, &pBuffer);
    D3D10_BUFFER_DESC globals{};
    if (pBuffer)
        pBuffer->GetDesc(&globals);

    D3D10_BUFFER_DESC desc{};
    desc.ByteWidth = nBytes;
    desc.Usage = D3D10_USAGE_STAGING;
    desc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;

    ID3D10Buffer* pStaging = nullptr;
    if (globals.ByteWidth == nGrassGlobalsSize && SUCCEEDED(pDevice->CreateBuffer(&desc, nullptr, &pStaging)))
    {
        D3D10_BOX box{ nFirst, 0, 0, nFirst + nBytes, 1, 1 };
        pDevice->CopySubresourceRegion(pStaging, 0, 0, 0, 0, pBuffer, 0, &box);
        float* pValues = nullptr;
        if (SUCCEEDED(pStaging->Map(D3D10_MAP_READ, 0, reinterpret_cast<void**>(&pValues))))
        {
            fprintf(pLog, " slice");
            for (UINT i = 0; i < nBytes / 4; i++)
                fprintf(pLog, " %g", pValues[i]);
            pStaging->Unmap();
        }
    }

    SafeRelease(pStaging);
    SafeRelease(pBuffer);
}

// NewLightingDataProvider's shadow registers 7 to 24, from whichever of the first three slots holds it.
static void LogCascadeConstants(ID3D10Device* pDevice)
{
    static constexpr UINT nLightingSize = 400;
    static constexpr UINT nFirst = 7 * 16;
    static constexpr UINT nBytes = 18 * 16;

    ID3D10Buffer* pBuffers[3]{};
    pDevice->PSGetConstantBuffers(0, 3, pBuffers);
    for (UINT nSlot = 0; nSlot < 3; nSlot++)
    {
        D3D10_BUFFER_DESC lighting{};
        if (pBuffers[nSlot])
            pBuffers[nSlot]->GetDesc(&lighting);
        if (lighting.ByteWidth != nLightingSize)
            continue;

        D3D10_BUFFER_DESC desc{};
        desc.ByteWidth = nBytes;
        desc.Usage = D3D10_USAGE_STAGING;
        desc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;

        ID3D10Buffer* pStaging = nullptr;
        if (SUCCEEDED(pDevice->CreateBuffer(&desc, nullptr, &pStaging)))
        {
            D3D10_BOX box{ nFirst, 0, 0, nFirst + nBytes, 1, 1 };
            pDevice->CopySubresourceRegion(pStaging, 0, 0, 0, 0, pBuffers[nSlot], 0, &box);
            float* pValues = nullptr;
            if (SUCCEEDED(pStaging->Map(D3D10_MAP_READ, 0, reinterpret_cast<void**>(&pValues))))
            {
                fprintf(pLog, " cascades%u", nSlot);
                for (UINT i = 0; i < nBytes / 4; i++)
                    fprintf(pLog, " %g", pValues[i]);
                pStaging->Unmap();
            }
        }
        SafeRelease(pStaging);
        break;
    }

    for (auto*& pBuffer : pBuffers)
        SafeRelease(pBuffer);
}

static void LogOutputStates(ID3D10Device* pDevice, ID3D10Resource* pTarget)
{
    ID3D10BlendState* pBlend = nullptr;
    FLOAT factor[4]{};
    UINT nMask = 0;
    pDevice->OMGetBlendState(&pBlend, factor, &nMask);
    if (pBlend)
    {
        D3D10_BLEND_DESC desc{};
        pBlend->GetDesc(&desc);
        fprintf(pLog, " a2c %d blend %d", desc.AlphaToCoverageEnable, desc.BlendEnable[0]);
    }

    ID3D10DepthStencilState* pDepth = nullptr;
    UINT nRef = 0;
    pDevice->OMGetDepthStencilState(&pDepth, &nRef);
    if (pDepth)
    {
        D3D10_DEPTH_STENCIL_DESC desc{};
        pDepth->GetDesc(&desc);
        fprintf(pLog, " zfunc %d zwrite %d", desc.DepthFunc, desc.DepthWriteMask);
    }

    ID3D10Texture2D* pTexture = nullptr;
    if (pTarget && SUCCEEDED(pTarget->QueryInterface(__uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&pTexture))))
    {
        D3D10_TEXTURE2D_DESC desc{};
        pTexture->GetDesc(&desc);
        fprintf(pLog, " samples %u", desc.SampleDesc.Count);
    }

    SafeRelease(pTexture);
    SafeRelease(pDepth);
    SafeRelease(pBlend);
}

// Bytecode of every shader created since the device appeared, so a capture can save the ones it draws with.
static std::mutex CodeLock;
static std::unordered_map<void*, std::vector<uint8_t>> ShaderCode;

static void RememberCode(void* pShader, const void* pCode, SIZE_T nSize)
{
    const auto* pBytes = static_cast<const uint8_t*>(pCode);
    std::lock_guard lock(CodeLock);
    ShaderCode[pShader].assign(pBytes, pBytes + nSize);
}

// Zero when there is no shader or it was made before the hooks.
static uint64_t ShaderHash(const char* szKind, void* pShader)
{
    if (!pShader)
        return 0;

    const auto [entry, bNew] = ShaderHashes.try_emplace(pShader, 0);
    if (!bNew)
        return entry->second;

    std::lock_guard lock(CodeLock);
    if (const auto code = ShaderCode.find(pShader); code != ShaderCode.end())
        entry->second = SaveShader(szKind, code->second);
    return entry->second;
}

// A texture the first time a capture samples it. Targets are saved on their own.
static void LogTexture(ID3D10Device* pDevice, ID3D10ShaderResourceView* pView)
{
    ID3D10Resource* pResource = nullptr;
    pView->GetResource(&pResource);
    pResource->Release(); // the view keeps it
    if (!SeenObjects.insert(pResource).second)
        return;

    fprintf(pLog, "     texture %p", static_cast<void*>(pResource));
    ID3D10Texture2D* pTexture = nullptr;
    if (FAILED(pResource->QueryInterface(__uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&pTexture))))
    {
        fprintf(pLog, " not saved, not 2D\n");
        return;
    }

    // The texture itself may be typeless, the view is not.
    D3D10_SHADER_RESOURCE_VIEW_DESC view{};
    D3D10_TEXTURE2D_DESC desc{};
    pView->GetDesc(&view);
    pTexture->GetDesc(&desc);
    fprintf(pLog, " %ux%u fmt %u", desc.Width, desc.Height, view.Format);

    if (desc.BindFlags & (D3D10_BIND_RENDER_TARGET | D3D10_BIND_DEPTH_STENCIL))
    {
        fprintf(pLog, " target\n");
        pTexture->Release();
        return;
    }

    bool bSaved = false;
    ID3D10Texture2D* pStaging = StagingCopy(pDevice, pTexture);
    D3D10_MAPPED_TEXTURE2D mapped{};
    if (pStaging && SUCCEEDED(pStaging->Map(0, D3D10_MAP_READ, 0, &mapped)))
    {
        bSaved = SaveTexture(pResource, view.Format, static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
                             desc.Width, desc.Height);
        pStaging->Unmap(0);
    }
    fputs(bSaved ? "\n" : " not saved\n", pLog);

    SafeRelease(pStaging);
    pTexture->Release();
}

static void LogDraw(ID3D10Device* pDevice, const char* szKind, uint32_t nCount, uint32_t nInstances)
{
    ID3D10RenderTargetView* pTargetView = nullptr;
    ID3D10DepthStencilView* pDepthView = nullptr;
    ID3D10VertexShader* pVertex = nullptr;
    ID3D10PixelShader* pPixel = nullptr;
    pDevice->OMGetRenderTargets(1, &pTargetView, &pDepthView);
    pDevice->VSGetShader(&pVertex);
    pDevice->PSGetShader(&pPixel);

    ID3D10Resource* pTarget = nullptr;
    if (pTargetView)
        pTargetView->GetResource(&pTarget);

    StepTarget(pDevice, pTarget);
    StepDepth(pDevice, pDepthView);

    D3D10_PRIMITIVE_TOPOLOGY eTopology = D3D10_PRIMITIVE_TOPOLOGY_UNDEFINED;
    pDevice->IAGetPrimitiveTopology(&eTopology);

    fprintf(pLog, "%04u %s topology %u count %u instances %u rt %p ds %p", nIndex++, szKind, eTopology, nCount,
            nInstances, static_cast<void*>(pTarget), static_cast<void*>(pDepthView));
    fprintf(pLog, " vs %p %016llx ps %p %016llx", static_cast<void*>(pVertex), ShaderHash("vs", pVertex),
            static_cast<void*>(pPixel), ShaderHash("ps", pPixel));

    D3D10_VIEWPORT viewport{};
    UINT nViewports = 1;
    pDevice->RSGetViewports(&nViewports, &viewport);
    fprintf(pLog, " viewport %d %d %u %u z %g %g", viewport.TopLeftX, viewport.TopLeftY, viewport.Width,
            viewport.Height, viewport.MinDepth, viewport.MaxDepth);

    static constexpr UINT nSlots = 16;
    ID3D10ShaderResourceView* pViews[nSlots * 2]{}; // pixel shader's, then vertex shader's
    pDevice->PSGetShaderResources(0, nSlots, pViews);
    pDevice->VSGetShaderResources(0, nSlots, pViews + nSlots);
    for (UINT i = 0; i < nSlots * 2; i++)
    {
        ID3D10Resource* pResource = nullptr;
        if (pViews[i])
            pViews[i]->GetResource(&pResource);
        if (pResource)
            fprintf(pLog, " %s%u %p", i < nSlots ? "t" : "vt", i % nSlots, static_cast<void*>(pResource));
        SafeRelease(pResource);
    }
    LogOutputStates(pDevice, pTarget);
    LogPixelConstants(pDevice);
    LogCascadeConstants(pDevice);
    LogSliceConstants(pDevice);
    LogCallers();

    for (auto*& pView : pViews)
    {
        if (pView)
            LogTexture(pDevice, pView);
        SafeRelease(pView);
    }
    SafeRelease(pTarget);
    SafeRelease(pPixel);
    SafeRelease(pVertex);
    SafeRelease(pDepthView);
    SafeRelease(pTargetView);
}

// An input layout cannot be asked what it holds, so each is described when the game makes it.
struct LayoutInfo
{
    std::string szElements;
    uint32_t nInstanceSlots = 0; // a bit per slot
};
static std::unordered_map<void*, LayoutInfo> Layouts;

static void RememberLayout(void* pLayout, const D3D10_INPUT_ELEMENT_DESC* pElements, UINT nElements)
{
    LayoutInfo info;
    for (UINT i = 0; i < nElements; i++)
    {
        const auto& element = pElements[i];
        info.szElements += std::format(", {}{} slot {} offset {} fmt {}", element.SemanticName, element.SemanticIndex,
                                       element.InputSlot, static_cast<int32_t>(element.AlignedByteOffset),
                                       static_cast<uint32_t>(element.Format));
        if (element.InputSlotClass == D3D10_INPUT_PER_INSTANCE_DATA)
            info.nInstanceSlots |= 1u << element.InputSlot;
    }

    std::lock_guard lock(CodeLock);
    Layouts[pLayout] = std::move(info);
}

// Logs the bound layout, in full the first time, and returns which slots hold instances.
static uint32_t LogLayout(ID3D10Device* pDevice)
{
    ID3D10InputLayout* pLayout = nullptr;
    pDevice->IAGetInputLayout(&pLayout);
    if (!pLayout)
        return 0;

    fprintf(pLog, "     layout %p", static_cast<void*>(pLayout));
    const bool bNew = SeenObjects.insert(pLayout).second;
    uint32_t nInstanceSlots = 0;

    std::lock_guard lock(CodeLock);
    if (const auto layout = Layouts.find(pLayout); layout != Layouts.end())
    {
        nInstanceSlots = layout->second.nInstanceSlots;
        if (bNew)
            fputs(layout->second.szElements.c_str(), pLog);
    }
    else
    {
        fputs(" unknown, made before the hooks", pLog);
    }
    fputc('\n', pLog);
    pLayout->Release();
    return nInstanceSlots;
}

// What a draw reads. The indices are set only by indexed ones, whose vertices count from the base vertex.
struct DrawRange
{
    INT nFirstVertex;
    UINT nVertices;
    UINT nFirstIndex;
    UINT nIndices;
    UINT nFirstInstance;
    UINT nInstances;
};

// Part of a buffer, clamped to its size.
static std::vector<uint8_t> ReadBuffer(ID3D10Device* pDevice, ID3D10Buffer* pBuffer, uint64_t nFirst, uint64_t nSize)
{
    D3D10_BUFFER_DESC desc{};
    pBuffer->GetDesc(&desc);
    const UINT nStart = static_cast<UINT>((std::min<uint64_t>)(nFirst, desc.ByteWidth));
    const UINT nBytes = static_cast<UINT>((std::min<uint64_t>)(nSize, desc.ByteWidth - nStart));
    std::vector<uint8_t> vData;
    if (nBytes == 0)
        return vData;

    desc = {};
    desc.ByteWidth = nBytes;
    desc.Usage = D3D10_USAGE_STAGING;
    desc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;

    ID3D10Buffer* pStaging = nullptr;
    if (SUCCEEDED(pDevice->CreateBuffer(&desc, nullptr, &pStaging)))
    {
        const D3D10_BOX box{ nStart, 0, 0, nStart + nBytes, 1, 1 };
        pDevice->CopySubresourceRegion(pStaging, 0, 0, 0, 0, pBuffer, 0, &box);
        uint8_t* pData = nullptr;
        if (SUCCEEDED(pStaging->Map(D3D10_MAP_READ, 0, reinterpret_cast<void**>(&pData))))
        {
            vData.assign(pData, pData + nBytes);
            pStaging->Unmap();
        }
    }
    SafeRelease(pStaging);
    return vData;
}

// Saves the indices and turns the range into the vertices they reach.
static void LogIndices(ID3D10Device* pDevice, DrawRange& range)
{
    ID3D10Buffer* pIndices = nullptr;
    DXGI_FORMAT eFormat = DXGI_FORMAT_UNKNOWN;
    UINT nOffset = 0;
    pDevice->IAGetIndexBuffer(&pIndices, &eFormat, &nOffset);
    if (!pIndices)
        return;

    const uint32_t nIndexSize = eFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
    const auto vIndices = ReadBuffer(pDevice, pIndices, nOffset + static_cast<uint64_t>(range.nFirstIndex) * nIndexSize,
                                     static_cast<uint64_t>(range.nIndices) * nIndexSize);
    fprintf(pLog, "     indices %p from %u %u bit", static_cast<void*>(pIndices), range.nFirstIndex, nIndexSize * 8);
    AppendBytes(vIndices.data(), vIndices.size());
    pIndices->Release();

    const auto reached = RangeOf(vIndices, nIndexSize);
    if (reached.nMin > reached.nMax)
        return;

    range.nFirstVertex += static_cast<INT>(reached.nMin);
    range.nVertices = reached.nMax - reached.nMin + 1;
}

static void LogBuffers(ID3D10Device* pDevice, DrawRange range)
{
    const uint32_t nInstanceSlots = LogLayout(pDevice);
    if (range.nIndices)
        LogIndices(pDevice, range);

    static constexpr UINT nMaxStreams = D3D10_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    ID3D10Buffer* pStreams[nMaxStreams]{};
    UINT nStrides[nMaxStreams]{};
    UINT nOffsets[nMaxStreams]{};
    pDevice->IAGetVertexBuffers(0, nMaxStreams, pStreams, nStrides, nOffsets);
    for (UINT i = 0; i < nMaxStreams; i++)
    {
        if (pStreams[i] && nStrides[i])
        {
            const bool bInstances = (nInstanceSlots >> i & 1) != 0;
            const uint64_t nFirst = bInstances ? range.nFirstInstance : (std::max)(range.nFirstVertex, 0);
            const uint64_t nCount = bInstances ? range.nInstances : range.nVertices;
            const auto vData = ReadBuffer(pDevice, pStreams[i], nOffsets[i] + nFirst * nStrides[i],
                                          nCount * nStrides[i]);
            fprintf(pLog, "     stream %u %p %s from %llu stride %u", i, static_cast<void*>(pStreams[i]),
                    bInstances ? "instances" : "vertices", nFirst, nStrides[i]);
            AppendBytes(vData.data(), vData.size());
        }
        SafeRelease(pStreams[i]);
    }
}

struct CountedDraw
{
    uint32_t nDraw;
    ID3D10Query* pQuery;
};
static std::vector<CountedDraw> CountedDraws;

// Logs a draw and makes it, counting the samples it passes.
template<typename Call>
static void LoggedDraw(ID3D10Device* pDevice, const void* pStack, const char* szKind, const DrawRange& range,
                       Call draw)
{
    const LoggedCall call(pStack);
    if (!call)
        return draw();

    CountedDraw counted{ nIndex, nullptr };
    LogDraw(pDevice, szKind, range.nIndices ? range.nIndices : range.nVertices, range.nInstances);
    LogBuffers(pDevice, range);
    const D3D10_QUERY_DESC desc{ D3D10_QUERY_OCCLUSION, 0 };
    if (SUCCEEDED(pDevice->CreateQuery(&desc, &counted.pQuery)))
        counted.pQuery->Begin();

    draw();
    if (counted.pQuery)
    {
        counted.pQuery->End();
        CountedDraws.push_back(counted);
    }
}

static void LogCounts()
{
    fprintf(pLog, "samples each draw passed\n");
    for (auto& [nDraw, pQuery] : CountedDraws)
    {
        UINT64 nPassed = 0;
        HRESULT hr;
        while ((hr = pQuery->GetData(&nPassed, sizeof(nPassed), 0)) == S_FALSE)
            SwitchToThread();
        if (hr == S_OK)
            fprintf(pLog, "%04u passed %llu\n", nDraw, nPassed);
        SafeRelease(pQuery);
    }
    CountedDraws.clear();
}

static void LogCopy(const char* szKind, ID3D10Resource* pSource, ID3D10Resource* pDest)
{
    fprintf(pLog, "%04u %s %p to %p", nIndex++, szKind, static_cast<void*>(pSource), static_cast<void*>(pDest));
    LogCallers();
}

// ID3D10Device vtable slots.
static constexpr size_t nDrawIndexedSlot = 8;
static constexpr size_t nDrawSlot = 9;
static constexpr size_t nDrawIndexedInstancedSlot = 14;
static constexpr size_t nDrawInstancedSlot = 15;
static constexpr size_t nCopySubresourceRegionSlot = 32;
static constexpr size_t nCopyResourceSlot = 33;
static constexpr size_t nClearRenderTargetViewSlot = 35;
static constexpr size_t nClearDepthStencilViewSlot = 36;
static constexpr size_t nResolveSubresourceSlot = 38;
static constexpr size_t nCreateInputLayoutSlot = 78;
static constexpr size_t nCreateVertexShaderSlot = 79;
static constexpr size_t nCreatePixelShaderSlot = 82;

static SafetyHookInline DrawIndexedHook{};
static SafetyHookInline DrawHook{};
static SafetyHookInline DrawIndexedInstancedHook{};
static SafetyHookInline DrawInstancedHook{};
static SafetyHookInline CopySubresourceRegionHook{};
static SafetyHookInline CopyResourceHook{};
static SafetyHookInline ClearRenderTargetViewHook{};
static SafetyHookInline ClearDepthStencilViewHook{};
static SafetyHookInline ResolveSubresourceHook{};
static SafetyHookInline CreateInputLayoutHook{};
static SafetyHookInline CreateVertexShaderHook{};
static SafetyHookInline CreatePixelShaderHook{};

static HRESULT STDMETHODCALLTYPE CreateInputLayout(ID3D10Device* pDevice, const D3D10_INPUT_ELEMENT_DESC* pElements,
                                                  UINT nElements, const void* pCode, SIZE_T nSize,
                                                  ID3D10InputLayout** ppLayout)
{
    const auto hr = CreateInputLayoutHook.stdcall<HRESULT>(pDevice, pElements, nElements, pCode, nSize, ppLayout);
    if (SUCCEEDED(hr) && ppLayout && *ppLayout)
        RememberLayout(*ppLayout, pElements, nElements);
    return hr;
}

// Hooked after the shadow filter's, so this sees the game's own bytecode.
static HRESULT STDMETHODCALLTYPE CreateVertexShader(ID3D10Device* pDevice, const void* pCode, SIZE_T nSize,
                                                   ID3D10VertexShader** ppShader)
{
    const auto hr = CreateVertexShaderHook.stdcall<HRESULT>(pDevice, pCode, nSize, ppShader);
    if (SUCCEEDED(hr) && ppShader && *ppShader)
        RememberCode(*ppShader, pCode, nSize);
    return hr;
}

static HRESULT STDMETHODCALLTYPE CreatePixelShader(ID3D10Device* pDevice, const void* pCode, SIZE_T nSize,
                                                  ID3D10PixelShader** ppShader)
{
    const auto hr = CreatePixelShaderHook.stdcall<HRESULT>(pDevice, pCode, nSize, ppShader);
    if (SUCCEEDED(hr) && ppShader && *ppShader)
        RememberCode(*ppShader, pCode, nSize);
    return hr;
}

static void __stdcall DrawIndexed(ID3D10Device* pDevice, UINT nCount, UINT nStart, INT nBase)
{
    const DrawRange range{ nBase, 0, nStart, nCount, 0, 1 };
    LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw indexed", range, [&]()
    {
        DrawIndexedHook.stdcall<void>(pDevice, nCount, nStart, nBase);
    });
}

static void __stdcall Draw(ID3D10Device* pDevice, UINT nCount, UINT nStart)
{
    const DrawRange range{ static_cast<INT>(nStart), nCount, 0, 0, 0, 1 };
    LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw", range, [&]()
    {
        DrawHook.stdcall<void>(pDevice, nCount, nStart);
    });
}

static void __stdcall DrawIndexedInstanced(ID3D10Device* pDevice, UINT nCount, UINT nInstances, UINT nStart,
                                           INT nBase, UINT nStartInstance)
{
    const DrawRange range{ nBase, 0, nStart, nCount, nStartInstance, nInstances };
    LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw indexed instanced", range, [&]()
    {
        DrawIndexedInstancedHook.stdcall<void>(pDevice, nCount, nInstances, nStart, nBase, nStartInstance);
    });
}

static void __stdcall DrawInstanced(ID3D10Device* pDevice, UINT nCount, UINT nInstances, UINT nStart,
                                    UINT nStartInstance)
{
    const DrawRange range{ static_cast<INT>(nStart), nCount, 0, 0, nStartInstance, nInstances };
    LoggedDraw(pDevice, _AddressOfReturnAddress(), "draw instanced", range, [&]()
    {
        DrawInstancedHook.stdcall<void>(pDevice, nCount, nInstances, nStart, nStartInstance);
    });
}

static void __stdcall CopySubresourceRegion(ID3D10Device* pDevice, ID3D10Resource* pDest, UINT nDest, UINT x, UINT y,
                                            UINT z, ID3D10Resource* pSource, UINT nSource, const D3D10_BOX* pBox)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
        LogCopy("copy region", pSource, pDest);
    CopySubresourceRegionHook.stdcall<void>(pDevice, pDest, nDest, x, y, z, pSource, nSource, pBox);
}

static void __stdcall CopyResource(ID3D10Device* pDevice, ID3D10Resource* pDest, ID3D10Resource* pSource)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
        LogCopy("copy", pSource, pDest);
    CopyResourceHook.stdcall<void>(pDevice, pDest, pSource);
}

static void __stdcall ResolveSubresource(ID3D10Device* pDevice, ID3D10Resource* pDest, UINT nDest,
                                         ID3D10Resource* pSource, UINT nSource, DXGI_FORMAT eFormat)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
        LogCopy("resolve", pSource, pDest);
    ResolveSubresourceHook.stdcall<void>(pDevice, pDest, nDest, pSource, nSource, eFormat);
}

static void __stdcall ClearRenderTargetView(ID3D10Device* pDevice, ID3D10RenderTargetView* pView, const FLOAT* pColor)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
    {
        ID3D10Resource* pResource = nullptr;
        if (pView)
            pView->GetResource(&pResource);
        fprintf(pLog, "%04u clear rt %p color %.3f %.3f %.3f %.3f", nIndex++, static_cast<void*>(pResource),
                pColor[0], pColor[1], pColor[2], pColor[3]);
        LogCallers();
        SafeRelease(pResource);
    }
    ClearRenderTargetViewHook.stdcall<void>(pDevice, pView, pColor);
}

static void __stdcall ClearDepthStencilView(ID3D10Device* pDevice, ID3D10DepthStencilView* pView, UINT nFlags,
                                            FLOAT fDepth, UINT8 nStencil)
{
    if (const LoggedCall call(_AddressOfReturnAddress()); call)
    {
        fprintf(pLog, "%04u clear ds %p flags %u depth %g stencil %u", nIndex++, static_cast<void*>(pView), nFlags,
                fDepth, nStencil);
        LogCallers();
    }
    ClearDepthStencilViewHook.stdcall<void>(pDevice, pView, nFlags, fDepth, nStencil);
}

static void Install(ID3D10Device* pDevice)
{
    auto** ppVTable = *reinterpret_cast<void***>(pDevice);
    DrawIndexedHook = safetyhook::create_inline(ppVTable[nDrawIndexedSlot], DrawIndexed);
    DrawHook = safetyhook::create_inline(ppVTable[nDrawSlot], Draw);
    DrawIndexedInstancedHook = safetyhook::create_inline(ppVTable[nDrawIndexedInstancedSlot], DrawIndexedInstanced);
    DrawInstancedHook = safetyhook::create_inline(ppVTable[nDrawInstancedSlot], DrawInstanced);
    CopySubresourceRegionHook = safetyhook::create_inline(ppVTable[nCopySubresourceRegionSlot], CopySubresourceRegion);
    CopyResourceHook = safetyhook::create_inline(ppVTable[nCopyResourceSlot], CopyResource);
    ClearRenderTargetViewHook = safetyhook::create_inline(ppVTable[nClearRenderTargetViewSlot], ClearRenderTargetView);
    ClearDepthStencilViewHook = safetyhook::create_inline(ppVTable[nClearDepthStencilViewSlot], ClearDepthStencilView);
    ResolveSubresourceHook = safetyhook::create_inline(ppVTable[nResolveSubresourceSlot], ResolveSubresource);
    CreateInputLayoutHook = safetyhook::create_inline(ppVTable[nCreateInputLayoutSlot], CreateInputLayout);
    CreateVertexShaderHook = safetyhook::create_inline(ppVTable[nCreateVertexShaderSlot], CreateVertexShader);
    CreatePixelShaderHook = safetyhook::create_inline(ppVTable[nCreatePixelShaderSlot], CreatePixelShader);
}

static void FrameEnd(ID3D10Device* pDevice, IDXGISwapChain* pSwapChain)
{
    static bool bInstalled = false;
    if (!std::exchange(bInstalled, true))
        Install(pDevice);

    if (!UpdateCapture())
        return;

    const LoggedCall call;
    StepTarget(pDevice, nullptr);
    StepDepth(pDevice, nullptr);

    // Fetched fresh: a held reference to buffer zero fails the next ResizeBuffers.
    ID3D10Texture2D* pBackBuffer = nullptr;
    if (pSwapChain
        && SUCCEEDED(pSwapChain->GetBuffer(0, __uuidof(ID3D10Texture2D), reinterpret_cast<void**>(&pBackBuffer))))
    {
        SaveResource(pDevice, pBackBuffer, "final");
        pBackBuffer->Release();
    }
    LogCounts();
    Finish();
}

}

// After the gamma pass and the settings panel, so a capture starts on a clean frame boundary.
static constexpr int nAfterPanelPriority = 1000;

class FrameCapture
{
public:
    FrameCapture()
    {
        JackalFix::onDuniaInitEvent() += []()
        {
            ApplyAndWatch([]()
            {
                nCaptureKey = ParseKeyName(JackalFixSettings.GetString(PREF_DEBUGCAPTUREKEY));

                static bool bWatching = false;
                if (nCaptureKey && !std::exchange(bWatching, true))
                    CreateThreadAutoClose(nullptr, 0, WatchKey, nullptr, 0, nullptr);
            });
        };

        JackalFix::onFrameEndDX9Event().add([](void* pDevice)
        {
            if (pDevice)
                dx9::FrameEnd(static_cast<IDirect3DDevice9*>(pDevice));
        }, nAfterPanelPriority);

        JackalFix::onFrameEndDX10Event().add([](void* pDevice, void* pSwapChain)
        {
            if (pDevice)
                dx10::FrameEnd(static_cast<ID3D10Device*>(pDevice), static_cast<IDXGISwapChain*>(pSwapChain));
        }, nAfterPanelPriority);

        JackalFix::onDeviceResetEvent() += []()
        {
            const LoggedCall call;
            dx9::ReleaseHeld();
            Stop();
        };
    }
} FrameCapture;
