#include "ManualMapInit.hpp"

#include <atomic>
#include <intrin.h>

#pragma warning(push)
#pragma warning(disable : 4214 4201)

struct MyUnicodeString
{
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct MyLdrEntry
{
    LIST_ENTRY InLoadOrderLinks;
    LIST_ENTRY InMemoryOrderLinks;
    LIST_ENTRY InInitializationOrderLinks;
    PVOID DllBase;
    PVOID EntryPoint;
    ULONG SizeOfImage;
    MyUnicodeString FullDllName;
    MyUnicodeString BaseDllName;
    ULONG Flags;
    SHORT LoadCount;
    SHORT TlsIndex;
    LIST_ENTRY HashLinks;
    ULONG TimeDateStamp;
};

struct MyPebLdr
{
    ULONG Length;
    BOOL Initialized;
    PVOID SsHandle;
    LIST_ENTRY InLoadOrderModuleList;
    LIST_ENTRY InMemoryOrderModuleList;
    LIST_ENTRY InInitializationOrderModuleList;
};

#pragma warning(pop)

extern BOOL WINAPI GlInternalAttachBody(HMODULE module);

extern "C" unsigned __int64 __security_cookie;

namespace
{
    static wchar_t sFakeDllName[] = L"dxgi1_6.dll";
    static MyLdrEntry sLdrEntry{};
    static std::atomic<bool> sAttachRequested{ false };

    static void InitSecurityCookie()
    {
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        __security_cookie = static_cast<unsigned __int64>(li.QuadPart) ^
                            (static_cast<unsigned __int64>(GetCurrentThreadId()) << 16) ^
                            (static_cast<unsigned __int64>(li.QuadPart) << 32);
        if (!__security_cookie)
            __security_cookie = 0xBB40E64E00002B99ULL;
    }

    static void LinkList(LIST_ENTRY* head, LIST_ENTRY* entry)
    {
        entry->Flink = head;
        entry->Blink = head->Blink;
        head->Blink->Flink = entry;
        head->Blink = entry;
    }

    static void PebStealthInsert(HMODULE module)
    {
        auto* peb = reinterpret_cast<BYTE*>(__readgsqword(0x60));
        auto* ldr = *reinterpret_cast<MyPebLdr**>(peb + 0x18);

        auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(module);
        auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(reinterpret_cast<BYTE*>(module) + dos->e_lfanew);

        sLdrEntry.DllBase = module;
        sLdrEntry.SizeOfImage = nt->OptionalHeader.SizeOfImage;
        sLdrEntry.EntryPoint = reinterpret_cast<PVOID>(reinterpret_cast<BYTE*>(module) + nt->OptionalHeader.AddressOfEntryPoint);
        sLdrEntry.BaseDllName.Buffer = sFakeDllName;
        sLdrEntry.BaseDllName.Length = static_cast<USHORT>(sizeof(sFakeDllName) - sizeof(wchar_t));
        sLdrEntry.BaseDllName.MaximumLength = sizeof(sFakeDllName);
        sLdrEntry.FullDllName = sLdrEntry.BaseDllName;
        sLdrEntry.Flags = 0x80004;
        sLdrEntry.LoadCount = 1;

        LinkList(&ldr->InLoadOrderModuleList, &sLdrEntry.InLoadOrderLinks);
        LinkList(&ldr->InMemoryOrderModuleList, &sLdrEntry.InMemoryOrderLinks);
        LinkList(&ldr->InInitializationOrderModuleList, &sLdrEntry.InInitializationOrderLinks);

        InitSecurityCookie();
    }

    static void SelfWhitelistModule(HMODULE module)
    {
        if (!module)
            return;
        __try
        {
            auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(module);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE)
                return;
            auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS>(reinterpret_cast<BYTE*>(module) + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE)
                return;

            const IMAGE_SECTION_HEADER* secs = IMAGE_FIRST_SECTION(nt);
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
            {
                DWORD sz = secs[i].Misc.VirtualSize ? secs[i].Misc.VirtualSize : secs[i].SizeOfRawData;
                if (!sz)
                    continue;
                LPVOID addr = reinterpret_cast<BYTE*>(module) + secs[i].VirtualAddress;
                DWORD prot = PAGE_READONLY;
                const DWORD ch = secs[i].Characteristics;
                if (ch & IMAGE_SCN_MEM_EXECUTE)
                    prot = PAGE_EXECUTE_READ;
                else if (ch & IMAGE_SCN_MEM_WRITE)
                    prot = PAGE_READWRITE;
                DWORD old = 0;
                VirtualProtect(addr, sz, prot, &old);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    static void WipePeHeader(HMODULE module)
    {
        if (!module)
            return;
        __try
        {
            DWORD old = 0;
            if (VirtualProtect(module, 0x1000, PAGE_READWRITE, &old))
            {
                SecureZeroMemory(module, 0x1000);
                VirtualProtect(module, 0x1000, old, &old);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    static DWORD WINAPI AttachThreadProc(LPVOID param)
    {
        const HMODULE module = reinterpret_cast<HMODULE>(param);
        __try
        {
            Sleep(100 + (GetTickCount() % 200));
            SelfWhitelistModule(module);
            GlInternalAttachBody(module);
            WipePeHeader(module);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        return 0;
    }
} // namespace

void GlInternalRequestAttach(HMODULE module)
{
    if (!module)
        return;
    bool expected = false;
    if (!sAttachRequested.compare_exchange_strong(expected, true))
        return;

    InitSecurityCookie();
    HANDLE thread = CreateThread(nullptr, 0, AttachThreadProc, module, 0, nullptr);
    if (thread)
        CloseHandle(thread);
}