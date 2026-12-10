#include "../Includes.h"

class CDriver
{
private:
    HANDLE RobloxHandle = nullptr;
    HMODULE NtdllHandle = nullptr;
public:
    void Initialize(DWORD pid);
    bool LoadKernelDriver();

    HMODULE GetNtdllHandle() const {
        return this->NtdllHandle;
    }

    HANDLE GetRobloxHandle() const {
        return this->RobloxHandle;
    }

    bool IsMemoryValid(uintptr_t Address)
    {
        if (!RobloxHandle)
            return false;

        MEMORY_BASIC_INFORMATION MemoryInfo;
        if (VirtualQueryEx(RobloxHandle, (void*)Address, &MemoryInfo, sizeof(MEMORY_BASIC_INFORMATION)) == 0)
            return false;

        return (MemoryInfo.State == MEM_COMMIT) &&
               !(MemoryInfo.Protect & (PAGE_NOACCESS | PAGE_GUARD));
    }

    LPVOID AllocateVirtualMemory(size_t Size, DWORD Type = MEM_COMMIT | MEM_RESERVE, DWORD Protected = PAGE_READWRITE) {
        if (!RobloxHandle) {
            return 0;
        }

        auto AllocatedMemory = VirtualAllocEx(RobloxHandle, nullptr, Size, Type, Protected);

        return AllocatedMemory ? AllocatedMemory : 0;
    }

    template <class T>
    T ReadPointer(const uintptr_t Pointer)
    {
        T Value = {};
        if (!RobloxHandle) {
            return Value;
        }

        bool Valid = false;
        for (auto Attempts = 0; Attempts < 5; Attempts++)
        {
            if (this->IsMemoryValid(Pointer))
            {
                Valid = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        if (!Valid)
            return Value;

        SIZE_T Readed = 0;

        BOOL Success = ReadProcessMemory(RobloxHandle, reinterpret_cast<LPCVOID>(Pointer), &Value, sizeof(T), &Readed);
        if (!Success || Readed != sizeof(T)) {
            return Value;
        }

        return Value;
    }

    template <class T>
    void WritePointer(const uintptr_t OldPointer, const T& ReplacePointer)
    {
        if (!RobloxHandle) {
            return;
        }

        bool Valid = false;
        for (auto Attempts = 0; Attempts < 5; Attempts++)
        {
            if (this->IsMemoryValid(OldPointer))
            {
                Valid = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        if (!Valid)
            return;

        SIZE_T Written = 0;

        BOOL Success = WriteProcessMemory(RobloxHandle, reinterpret_cast<LPVOID>(OldPointer), &ReplacePointer, sizeof(T), &Written);
        if (!Success || Written != sizeof(T)) {
            return;
        }

        return;
    }
};

inline auto Driver = std::make_unique<CDriver>();
