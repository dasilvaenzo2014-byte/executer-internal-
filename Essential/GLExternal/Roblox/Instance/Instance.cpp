#include "Instance.hpp"

#include "../../Driver/Driver.hpp"
#include "../Offsets.hpp"
#include <vector>
#include <unordered_map>
#include <mutex>

bool RobloxInstance::Valid(bool SkipCheck) {
    if (!this->Self) {
        return false;
    }

    if (this->Self <= 1000 || this->Self >= 0x7FFFFFFFFFFF) {
        return false;
    }

    if (!SkipCheck)
    {
        return Driver->IsMemoryValid(this->Self);
    }

    return true;
};

static std::string ConvertString(uintptr_t Address)
{
    HANDLE hProc = Driver->GetRobloxHandle();
    if (!hProc || !Address) return {};

    size_t Size = 0; SIZE_T rd = 0;
    if (!ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(Address + 0x10), &Size, sizeof(Size), &rd) || rd != sizeof(Size))
        return {};
    if (!Size || Size > 2048) return {};

    uintptr_t DataPtr = Address;
    if (Size >= 16) {
        if (!ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(Address), &DataPtr, sizeof(DataPtr), &rd) || rd != sizeof(DataPtr))
            return {};
        if (!DataPtr) return {};
    }

    std::string result(Size, '\0');
    if (!ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(DataPtr), &result[0], Size, &rd) || rd == 0)
        return {};
    result.resize(rd);
    auto np = result.find('\0');
    if (np != std::string::npos) result.resize(np);
    return result;
}

// Cached DataModel address (found once per session via heap scan)
static uintptr_t s_dataModel = 0;

static bool IsGameDataModel(RobloxInstance& dm)
{
    if (!dm.FindFirstChild("StarterPlayer").Valid(false) &&
        !dm.FindFirstChild("CorePackages").Valid(false))
        return false;

    // Roblox runs both a "LuaApp" DataModel (whose RobloxGui.Modules only has Common)
    // and the in-game "Ugc" DataModel in the same process. Prefer the in-game one.
    if (dm.Name() == "Ugc")
        return true;

    auto coreGui = dm.FindFirstChild("CoreGui");
    if (coreGui.Valid(false)) {
        auto robloxGui = coreGui.FindFirstChild("RobloxGui");
        if (robloxGui.Valid(false)) {
            auto modules = robloxGui.FindFirstChild("Modules");
            if (modules.Valid(false) && modules.FindFirstChild("PlayerList").Valid(false))
                return true;
        }
    }

    return false;
}

RobloxInstance RobloxInstance::GetDataModel()
{
    // FakeDataModelPointer (HyperionBase+0x7A8F908) is in Hyperion-encrypted .rdata.
    // RPM returns garbage from cold pages. Instead: scan heap for a "Workspace" service,
    // read its parent pointer at +0x60. DataModel has no parent (parent+0x60 == 0).

    if (s_dataModel) {
        RobloxInstance cached{}; cached.Self = s_dataModel;
        if (cached.Valid(false) && IsGameDataModel(cached)) {
            return cached;
        }
        s_dataModel = 0;
    }

    HANDLE hProc = Driver->GetRobloxHandle();
    if (!hProc) {
        Logger()->Error("GetDataModel: null process handle");
        return RobloxInstance{};
    }

    // Read .rdata bounds dynamically from RobloxPlayerBeta.exe PE headers
    uintptr_t vtLo = HyperionBase + 0x6438000;
    uintptr_t vtHi = HyperionBase + 0x8250000;
    {
        IMAGE_DOS_HEADER dos{};
        SIZE_T rd = 0;
        if (ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(HyperionBase), &dos, sizeof(dos), &rd) &&
            rd == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE)
        {
            IMAGE_NT_HEADERS64 nt{};
            if (ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(HyperionBase + dos.e_lfanew), &nt, sizeof(nt), &rd) &&
                rd == sizeof(nt) && nt.Signature == IMAGE_NT_SIGNATURE)
            {
                const uintptr_t secBase = HyperionBase + dos.e_lfanew + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) + nt.FileHeader.SizeOfOptionalHeader;
                for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i)
                {
                    IMAGE_SECTION_HEADER sec{};
                    if (ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(secBase + i * sizeof(IMAGE_SECTION_HEADER)), &sec, sizeof(sec), &rd) &&
                        rd == sizeof(sec))
                    {
                        if (memcmp(sec.Name, ".rdata", 6) == 0)
                        {
                            vtLo = HyperionBase + sec.VirtualAddress;
                            vtHi = vtLo + sec.Misc.VirtualSize;
                            break;
                        }
                    }
                }
            }
        }
    }
    const uintptr_t modLo = HyperionBase;
    const uintptr_t modHi = HyperionBase + 0xC000000;

    // Raw RPM — no VirtualQueryEx/retry overhead for the scan
    auto R64 = [&](uintptr_t a) -> uintptr_t {
        uintptr_t v = 0; SIZE_T r = 0;
        ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(a), &v, 8, &r);
        return r == 8 ? v : 0;
    };

    // Read Roblox name string: strPtr = value at inst+0x68 (pointer to std::string)
    auto ReadName = [&](uintptr_t strPtr) -> std::string {
        if (!strPtr || strPtr <= 0xFFFFu || strPtr > 0x7F0000000000ULL) return {};
        uintptr_t sz = R64(strPtr + 0x10);
        if (!sz || sz > 128) return {};
        uintptr_t data = sz >= 16 ? R64(strPtr) : strPtr;
        if (!data || data <= 0xFFFFu) return {};
        char buf[65]{};
        SIZE_T r = 0;
        ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(data), buf,
                          sz < 64 ? (SIZE_T)sz : (SIZE_T)64, &r);
        if (!r) return {};
        for (SIZE_T i = 0; i < r; ++i)
            if ((unsigned char)buf[i] < 32) { buf[i] = '\0'; break; }
        return std::string(buf);
    };

    uintptr_t fallbackDataModel = 0;
    std::vector<uint8_t> pg(16u * 1024u * 1024u);

    MEMORY_BASIC_INFORMATION mbi{};
    for (uintptr_t addr = 0x100000000ULL; addr < 0x200000000000ULL; ) {
        if (!VirtualQueryEx(hProc, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) {
            addr += 0x1000; continue;
        }
        SIZE_T rsz = (SIZE_T)(uintptr_t)mbi.RegionSize;
        if (!rsz) { addr += 0x1000; continue; }
        uintptr_t next = addr + (uintptr_t)rsz;

        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE
            && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))
            && (addr + (uintptr_t)rsz <= modLo || addr >= modHi))
        {
            for (SIZE_T chunkOff = 0; chunkOff < rsz; chunkOff += pg.size()) {
                SIZE_T toRead = (rsz - chunkOff < pg.size()) ? (rsz - chunkOff) : pg.size();
                SIZE_T rd = 0;
                if (!ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(addr + chunkOff), pg.data(), toRead, &rd)
                    || rd <= 0x68 + 8)
                    continue;

                for (uintptr_t off = 0; off + 0x68 + 8 <= rd; off += 8) {
                    uintptr_t vt = *reinterpret_cast<const uintptr_t*>(pg.data() + off);
                    if (vt < vtLo || vt >= vtHi) continue;

                    // candidate Instance at (addr+chunkOff+off); name ptr in buffer
                    uintptr_t namePtr = *reinterpret_cast<const uintptr_t*>(pg.data() + off + 0x68);
                    if (ReadName(namePtr) != "Workspace") continue;

                    // Read parent at +0x60
                    uintptr_t parentPtr = R64(addr + chunkOff + off + 0x60);
                    if (!parentPtr || parentPtr <= 0xFFFFu || parentPtr > 0x7F0000000000ULL) continue;

                    // Parent must be an Instance (vtable in .rdata)
                    uintptr_t parentVt = R64(parentPtr);
                    if (parentVt < vtLo || parentVt >= vtHi) continue;

                    // DataModel has no parent (root of hierarchy)
                    uintptr_t grandParent = R64(parentPtr + Offsets::ParentPointer);
                    if (grandParent != 0) continue;

                    RobloxInstance candidate{}; candidate.Self = parentPtr;

                    // Validate that candidate is the active in-game DataModel (not LuaApp)
                    if (IsGameDataModel(candidate)) {
                        s_dataModel = parentPtr;
                        pg.clear();
                        pg.shrink_to_fit();
                        return candidate;
                    }

                    if (!fallbackDataModel && candidate.Name() != "LuaApp") {
                        fallbackDataModel = parentPtr;
                    }
                }
            }
        }
        addr = next;
    }

    if (fallbackDataModel) {
        s_dataModel = fallbackDataModel;
        RobloxInstance result{}; result.Self = fallbackDataModel;
        return result;
    }

    Logger()->Error("Error getting DataModel - Workspace not found");
    return RobloxInstance{};
};

std::vector<RobloxInstance> RobloxInstance::GetChildren()
{
    std::vector<RobloxInstance> ChildrenList;

    uintptr_t childStart = 0;
    uintptr_t childEnd   = 0;

    HANDLE hProc = Driver->GetRobloxHandle();

    // Raw RPM helper reused throughout this function.
    auto R64 = [&](uintptr_t a) -> uintptr_t {
        uintptr_t v = 0; SIZE_T r = 0;
        if (hProc) ReadProcessMemory(hProc, reinterpret_cast<LPCVOID>(a), &v, 8, &r);
        return r == 8 ? v : 0;
    };

    // Heuristic: p is likely a real Instance if its vtable (+0x0), name pointer (+0x68),
    // and name string size (+0x68+0x10) all look sane. Confirmed offsets from live scan.
    auto LooksLikeInstance = [&](uintptr_t p) -> bool {
        if (!p || p <= 0xFFFF) return false;
        uintptr_t vt = R64(p);
        if (!vt || vt <= 0xFFFF) return false;
        uintptr_t namePtr = R64(p + Offsets::Name);
        if (!namePtr || namePtr <= 0xFFFF) return false;
        uintptr_t sz = R64(namePtr + 0x10);
        return sz > 0 && sz < 512;
    };

    // Phase 1 — brute-force scan of inline {begin,end} vector fields (0x50–0x200).
    // The children-vector offset is NOT universal across Instance subclasses post-update:
    // live scan confirmed CoreGui at +0xF0/+0xF8, DataModel at a different offset.
    // We validate the first vector element as a real Instance to reject false positives.
    if (hProc) {
        size_t bestChildCount = 0;
        uintptr_t bestStart = 0;
        uintptr_t bestEnd = 0;

        for (uintptr_t off = 0x50; off <= 0x200; off += 8) {
            uintptr_t cS = R64(this->Self + off);
            uintptr_t cE = R64(this->Self + off + 8);
            if (!cS || !cE || cE <= cS) continue;
            uintptr_t span = cE - cS;
            if (span > 0x100000 || span < 8) continue;

            // Do not accept a candidate based only on its first element:
            // unrelated fields can look like a short pointer range. Prefer
            // the range containing valid Instances parented by this object.
            size_t matchingChildren = 0;
            const uintptr_t slotCount = span / 8;
            for (uintptr_t i = 0; i < slotCount; ++i) {
                uintptr_t p = R64(cS + i * 8);
                if (!LooksLikeInstance(p)) continue;
                if (R64(p + Offsets::ParentPointer) == this->Self)
                    ++matchingChildren;
            }

            if (matchingChildren > bestChildCount) {
                bestChildCount = matchingChildren;
                bestStart = cS;
                bestEnd = cE;
            }
        }

        if (bestChildCount != 0) {
            childStart = bestStart;
            childEnd = bestEnd;
        }
    }

    // Phase 2 — legacy indirect-pointer path (pointer to heap std::vector object).
    // Kept as fallback for layouts where the Instance stores a pointer to the vector
    // rather than embedding it inline.
    if (!childStart) {
        const uintptr_t indirectOffsets[] = { Offsets::Children, 0x80, 0x78, 0x70, 0x68 };
        for (uintptr_t off : indirectOffsets) {
            if (!off) continue;
            uintptr_t vPtr = Driver->ReadPointer<uintptr_t>(this->Self + off);
            if (!vPtr || !Driver->IsMemoryValid(vPtr)) continue;
            uintptr_t cS = Driver->ReadPointer<uintptr_t>(vPtr + 0x0);
            uintptr_t cE = Driver->ReadPointer<uintptr_t>(vPtr + 0x8);
            if (!cS || !cE || cE <= cS || (cE - cS) > 0x100000) continue;
            uintptr_t first = R64(cS);
            if (!LooksLikeInstance(first)) continue;
            childStart = cS;
            childEnd   = cE;
            break;
        }
    }

    if (childStart && childEnd && childEnd > childStart && (childEnd - childStart) <= 0x100000) {
        // The vector's element stride (8 for raw Instance* pointers, 16 for
        // shared_ptr<Instance> with an interleaved control-block pointer)
        // cannot be inferred from the total byte span alone: a 2-element
        // raw-pointer vector is 16 bytes long too, which is indistinguishable
        // from a 1-element shared_ptr vector by size. Guessing stride 16
        // whenever the span is a multiple of 16 silently skips every other
        // raw pointer whenever the child count happens to make the span
        // divisible by 16 (e.g. exactly 2 children) — FindFirstChild/
        // WaitForFirstChild would then intermittently fail depending on the
        // exact child count, with no error anywhere.
        //
        // Instead, read every slot at stride 8 and see how many validate as
        // real Instances. Raw-pointer vectors validate at every slot; a
        // shared_ptr<Instance> vector validates at every *other* slot (the
        // control-block pointer in between is never a valid Instance), so
        // comparing full vs. half validation tells the two layouts apart
        // without relying on total size.
        std::vector<uintptr_t> rawPtrs;
        for (uintptr_t addr = childStart; addr < childEnd; addr += 8) {
            rawPtrs.push_back(Driver->ReadPointer<uintptr_t>(addr));
        }

        std::vector<RobloxInstance> stride8Children;
        for (uintptr_t p : rawPtrs) {
            RobloxInstance child{}; child.Self = p;
            if (child.Valid(true)) stride8Children.push_back(child);
        }

        if (!rawPtrs.empty() && stride8Children.size() == rawPtrs.size()) {
            // Every 8-byte slot is a valid Instance: raw-pointer layout.
            ChildrenList = std::move(stride8Children);
        } else if (rawPtrs.size() >= 2) {
            // Check the shared_ptr<Instance> hypothesis: slots at even
            // indices (the Instance* half of each pair) should all validate;
            // odd indices (the control block) should not be valid Instances.
            std::vector<RobloxInstance> stride16Children;
            bool matchesSharedPtrPattern = true;
            for (size_t i = 0; i + 1 < rawPtrs.size(); i += 2) {
                RobloxInstance child{}; child.Self = rawPtrs[i];
                if (!child.Valid(true)) { matchesSharedPtrPattern = false; break; }
                stride16Children.push_back(child);
            }
            if (matchesSharedPtrPattern && !stride16Children.empty()) {
                ChildrenList = std::move(stride16Children);
            } else {
                // Neither layout validated cleanly; fall back to whatever
                // the raw-pointer pass found rather than returning nothing.
                ChildrenList = std::move(stride8Children);
            }
        }

        if (!ChildrenList.empty()) {
            return ChildrenList;
        }
    }

    // DataModel flat-list fallback: Offsets::DataModelChildren is ONLY the DataModel's
    // own direct children (confirmed live 2026-12-08) — not a global flat Instance list.
    // This fallback only helps when this->Self == the DataModel itself.
    if (!hProc) return ChildrenList;

    // s_dataModel is a process-wide cache that is never invalidated on a
    // teleport/rejoin, when Roblox destroys and recreates the whole
    // DataModel. Using it here without revalidation risks reading through a
    // dangling pointer if GetChildren() is called in the window between the
    // teleport and the next GetDataModel() call, especially since the
    // allocator is likely to have handed that freed address to something
    // else by then (it would still look "readable" to a page-level check).
    uintptr_t targetDm = this->Self;
    if (s_dataModel)
    {
        RobloxInstance cachedDm{}; cachedDm.Self = s_dataModel;
        if (cachedDm.Valid(false) && IsGameDataModel(cachedDm))
            targetDm = s_dataModel;
        else
            s_dataModel = 0;
    }
    uintptr_t listBegin = R64(targetDm + Offsets::DataModelChildren);
    uintptr_t listEnd   = R64(targetDm + Offsets::DataModelChildren + 8);
    if (!listBegin || !listEnd || listEnd <= listBegin || listEnd - listBegin > 0x100000)
        return ChildrenList;

    for (uintptr_t addr = listBegin; addr < listEnd; addr += 8) {
        uintptr_t childAddr = R64(addr);
        if (!childAddr || childAddr <= 0xFFFFu || childAddr > 0x7F0000000000ULL) continue;
        uintptr_t parentPtr = R64(childAddr + Offsets::ParentPointer);
        if (parentPtr == this->Self) {
            RobloxInstance child{}; child.Self = childAddr;
            ChildrenList.push_back(child);
        }
    }
    return ChildrenList;
}


std::string RobloxInstance::Name()
{
    if (!this->Valid(true)) {
        Logger()->Error("Invalid address on Name");
        return "None";
    }

    const auto RealName = Driver->ReadPointer<uintptr_t>(this->Self + Offsets::Name);
    return RealName ? ConvertString(RealName) : "None";
}

std::string RobloxInstance::ClassName()
{
    if (!this->Valid(true)) {
        Logger()->Error("Invalid address on ClassName");
        return "None";
    }

    auto ClassDescriptor = Driver->ReadPointer<uint64_t>(this->Self + Offsets::ClassDescriptor);
    if (!ClassDescriptor)
        return "None";
    auto ClassName = Driver->ReadPointer<uint64_t>(ClassDescriptor + Offsets::ClassNameOffset);

    if (ClassName)
        return ConvertString(ClassName);

    return "None";
}

RobloxInstance RobloxInstance::FindFirstChild(std::string InstanceName)
{
    if (!this->Valid(true)) {
        Logger()->Error("Invalid address on FindFirstChild");
        return RobloxInstance(0);
    }

    for (auto& FetchedObject : this->GetChildren())
    {
        if (FetchedObject.Name() == InstanceName)
        {
            return static_cast<RobloxInstance>(FetchedObject);
        }
    }
    return RobloxInstance(0);
}

RobloxInstance RobloxInstance::WaitForChild(std::string InstanceName, int Maxtime) {
    RobloxInstance Found = FindFirstChild(InstanceName);
    if (Found.Valid(false))
        return Found;

    std::chrono::steady_clock::time_point Start = std::chrono::high_resolution_clock::now();
    auto Timeout = std::chrono::seconds(Maxtime);

    while (std::chrono::high_resolution_clock::now() - Start <= Timeout) {
        Found = FindFirstChild(InstanceName);
        if (Found.Valid(false))
            return Found;
        Sleep(100);
    }

    return RobloxInstance(0);
}

RobloxInstance RobloxInstance::FindFirstChildOfClass(std::string InstanceClass)
{
    if (!this->Valid(true)) {
        Logger()->Error("Invalid address on FindFirstChildOfClass");
        return RobloxInstance(0);
    }

    for (auto& FetchedObject : this->GetChildren())
    {
        if (FetchedObject.ClassName() == InstanceClass)
        {
            return static_cast<RobloxInstance>(FetchedObject);
        }
    }
    return RobloxInstance(0);
}

struct BytecodeBackup {
    uintptr_t moduleBytecodePtr = 0;
    uintptr_t ptrOff = 0x18;
    uintptr_t szOff = 0x28;
    uintptr_t oldBytecodePtr = 0;
    uintptr_t oldSize = 0;
    std::vector<uint8_t> originalBytes; // raw snapshot, only set when the first write was in-place
    LPVOID newBuffer = nullptr;
};
static std::mutex s_bytecodeMutex;
static std::unordered_map<uintptr_t, BytecodeBackup> s_bytecodeBackups;

void RobloxInstance::SetBytecode(std::string Bytecode) {
    if (!this->Valid(true)) {
        Logger()->Error("Invalid address on SetBytecode");
        return;
    }

    if (this->ClassName() == "ModuleScript")
    {
        if (Bytecode.empty()) {
            Logger()->Error("SetBytecode: Bytecode is empty!");
            return;
        }

        uintptr_t ModuleBytecodePointer = Driver->ReadPointer<uintptr_t>(this->Self + Offsets::ModuleScriptByteCode);
        if (!ModuleBytecodePointer) {
            Logger()->Error("SetBytecode: null ModuleBytecodePointer!");
            return;
        }

        uintptr_t ptrOff = 0x18;
        uintptr_t szOff = 0x28;
        uintptr_t OldBytecodePtr = Driver->ReadPointer<uintptr_t>(ModuleBytecodePointer + ptrOff);
        uintptr_t OldSize = Driver->ReadPointer<uintptr_t>(ModuleBytecodePointer + szOff);

        // Auto-detect ProtectedString layout (+0x18/+0x28 vs +0x10/+0x20)
        if (!Driver->IsMemoryValid(OldBytecodePtr) || OldSize == 0 || OldSize > 0x2000000)
        {
            uintptr_t altPtr = Driver->ReadPointer<uintptr_t>(ModuleBytecodePointer + 0x10);
            uintptr_t altSz = Driver->ReadPointer<uintptr_t>(ModuleBytecodePointer + 0x20);
            if (Driver->IsMemoryValid(altPtr) && altSz > 0 && altSz <= 0x2000000)
            {
                ptrOff = 0x10;
                szOff = 0x20;
                OldBytecodePtr = altPtr;
                OldSize = altSz;
            }
        }
        Logger()->Debug("SetBytecode layout: ptrOff=0x" + [](uintptr_t v){ std::ostringstream s; s << std::hex << v; return s.str(); }(ptrOff) + " oldSz=" + std::to_string(OldSize));

        // Snapshot the pristine original (pointer, size, layout offsets, and — if the write
        // below is going to land in-place — the raw original bytes) exactly once per
        // ModuleScript, before any write happens. RestoreBytecode() must always be able to
        // get back to this true original, no matter how many times SetBytecode() is called
        // afterwards or which layout/path (in-place vs reallocated) each call takes.
        {
            std::lock_guard<std::mutex> lock(s_bytecodeMutex);
            auto existing = s_bytecodeBackups.find(this->Self);
            // s_bytecodeBackups is keyed by this->Self, a raw instance address.
            // If Roblox frees this ModuleScript and the allocator later hands
            // the same address to a different instance, a stale entry from
            // the old instance would otherwise be reused here: RestoreBytecode()
            // would then write through pointers (oldBytecodePtr/moduleBytecodePtr)
            // that belong to an instance that no longer exists, corrupting
            // whatever now lives at those addresses. Guard against that by also
            // checking that the recorded moduleBytecodePtr still matches what we
            // just read for *this* instance; a mismatch means the entry is stale.
            bool stale = existing != s_bytecodeBackups.end() &&
                         existing->second.moduleBytecodePtr != ModuleBytecodePointer;
            if (stale)
            {
                Logger()->Error("SetBytecode: stale backup detected for recycled instance address; discarding old entry.");
                s_bytecodeBackups.erase(existing);
                existing = s_bytecodeBackups.end();
            }
            if (existing == s_bytecodeBackups.end())
            {
                BytecodeBackup pristine;
                pristine.moduleBytecodePtr = ModuleBytecodePointer;
                pristine.ptrOff = ptrOff;
                pristine.szOff = szOff;
                pristine.oldBytecodePtr = OldBytecodePtr;
                pristine.oldSize = OldSize;
                if (Driver->IsMemoryValid(OldBytecodePtr) && Bytecode.size() <= OldSize)
                {
                    pristine.originalBytes.resize(OldSize);
                    SIZE_T rd = 0;
                    if (!ReadProcessMemory(Driver->GetRobloxHandle(), reinterpret_cast<LPCVOID>(OldBytecodePtr),
                                            pristine.originalBytes.data(), OldSize, &rd) || rd != OldSize)
                    {
                        pristine.originalBytes.clear();
                        Logger()->Error("SetBytecode: failed to snapshot original bytecode bytes; RestoreBytecode will not recover content for this ModuleScript.");
                    }
                }
                s_bytecodeBackups[this->Self] = std::move(pristine);
            }
        }

        // If the new bytecode fits inside Roblox's existing native heap allocation,
        // write in-place so Roblox never frees a foreign VirtualAllocEx pointer on leave.
        if (Driver->IsMemoryValid(OldBytecodePtr) && Bytecode.size() <= OldSize)
        {
            SIZE_T Written = 0;
            if (WriteProcessMemory(Driver->GetRobloxHandle(), reinterpret_cast<LPVOID>(OldBytecodePtr),
                                   Bytecode.data(), Bytecode.size(), &Written) && Written == Bytecode.size())
            {
                Driver->WritePointer<uintptr_t>(ModuleBytecodePointer + szOff, Bytecode.size());
                Logger()->Debug("SetBytecode OK (in-place): ptr=" + std::to_string(OldBytecodePtr) + " sz=" + std::to_string(Bytecode.size()));
                return;
            }
        }

        // Allocate a fresh buffer in Roblox's process sized for the new bytecode.
        // Writing into OldBytecodePtr directly would overflow the heap whenever
        // the new bytecode is larger than the original buffer (STATUS_HEAP_CORRUPTION).
        LPVOID NewBuffer = Driver->AllocateVirtualMemory(Bytecode.size());
        if (!NewBuffer) {
            Logger()->Error("SetBytecode: VirtualAllocEx failed! err=" + std::to_string(GetLastError()));
            return;
        }

        SIZE_T Written = 0;
        if (!WriteProcessMemory(Driver->GetRobloxHandle(), NewBuffer,
                                Bytecode.data(), Bytecode.size(), &Written)
            || Written != Bytecode.size())
        {
            Logger()->Error("SetBytecode: WriteProcessMemory failed! err=" + std::to_string(GetLastError()));
            VirtualFreeEx(Driver->GetRobloxHandle(), NewBuffer, 0, MEM_RELEASE);
            return;
        }

        Driver->WritePointer<uintptr_t>(ModuleBytecodePointer + ptrOff, reinterpret_cast<uintptr_t>(NewBuffer));
        Driver->WritePointer<uintptr_t>(ModuleBytecodePointer + szOff, Bytecode.size());
        Logger()->Debug("SetBytecode OK: ptr=" + std::to_string(reinterpret_cast<uintptr_t>(NewBuffer)) + " sz=" + std::to_string(Bytecode.size()));

        // Pristine backup already exists (created above). Just track the live allocated
        // buffer so RestoreBytecode() can free it, and free whichever buffer this call
        // is replacing instead of leaking it.
        LPVOID previousBuffer = nullptr;
        {
            std::lock_guard<std::mutex> lock(s_bytecodeMutex);
            auto it = s_bytecodeBackups.find(this->Self);
            if (it != s_bytecodeBackups.end())
            {
                previousBuffer = it->second.newBuffer;
                it->second.moduleBytecodePtr = ModuleBytecodePointer;
                it->second.newBuffer = NewBuffer;
            }
        }
        if (previousBuffer)
        {
            VirtualFreeEx(Driver->GetRobloxHandle(), previousBuffer, 0, MEM_RELEASE);
        }
    }
}

void RobloxInstance::RestoreBytecode() {
    BytecodeBackup backup;
    {
        std::lock_guard<std::mutex> lock(s_bytecodeMutex);
        auto it = s_bytecodeBackups.find(this->Self);
        if (it == s_bytecodeBackups.end())
            return;
        backup = it->second;
        s_bytecodeBackups.erase(it);
    }

    if (backup.moduleBytecodePtr) {
        // Restore the raw bytes first (only set when the first SetBytecode() call wrote
        // in-place and overwrote them), THEN swap the pointer/size fields back. Doing it
        // in this order means the live pointer still targets this address while we're
        // writing to it, whichever path (in-place or reallocated) the last call took.
        if (!backup.originalBytes.empty() && backup.oldBytecodePtr) {
            WriteProcessMemory(Driver->GetRobloxHandle(), reinterpret_cast<LPVOID>(backup.oldBytecodePtr),
                                backup.originalBytes.data(), backup.originalBytes.size(), nullptr);
        }
        Driver->WritePointer<uintptr_t>(backup.moduleBytecodePtr + backup.ptrOff, backup.oldBytecodePtr);
        Driver->WritePointer<uintptr_t>(backup.moduleBytecodePtr + backup.szOff, backup.oldSize);
    }
    if (backup.newBuffer) {
        VirtualFreeEx(Driver->GetRobloxHandle(), backup.newBuffer, 0, MEM_RELEASE);
    }
}

void RobloxInstance::RemoveCoreDetections()
{
    if (!this->Valid(true)) {
        Logger()->Error("Invalid address on RemoveCoreDetections");
        return;
    }

    // In version-2c6fd5e09aaf4cfa, ModuleScript size is 0x180; 0x19C/0x1A0 are out-of-bounds
    // into the adjacent Instance. Both Jest (CorePackages) and cloned RobloxGui modules
    // are already in Core context.
}

RobloxInstance RobloxInstance::ObjectValue()
{
    return Driver->ReadPointer<RobloxInstance>(this->Self + Offsets::ValueBase);
}

void RobloxInstance::SetObjectValue(const RobloxInstance& Target)
{
    if (!this->Valid(true)) {
        Logger()->Error("Invalid address on SetObjectValue");
        return;
    }
    Driver->WritePointer<uintptr_t>(this->Self + Offsets::ValueBase, Target.Self);
}
