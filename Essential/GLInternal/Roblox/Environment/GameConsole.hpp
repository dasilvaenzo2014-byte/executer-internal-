#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

// Mirrors Roblox's own LogService output (print/warn/error from any script, not just
// ours) into a buffer the ImGui menu can render directly -- so pass/fail from a UNC
// test script shows up in-game instead of needing the real Developer Console open.
// Environment.cpp feeds this from a Lua-side LogService.MessageOut connection (see
// the bootstrap queued in Environment::Initialize); Menu.cpp only ever reads a
// snapshot, never touches Lua state from here.
namespace GameConsole
{
    struct ConsoleLine
    {
        uint64_t id;          // stable identity for this line, so the GUI can delete
                               // one specific line (e.g. a stray print("hi")) by id
                               // instead of only being able to Clear() everything.
        std::string type;     // "MessageError" / "MessageWarning" / "MessageInfo" / "MessageOutput"
        std::string message;
    };

    namespace detail
    {
        constexpr size_t kMaxLines = 2000; // bounded -- same rule as the GC heap walk: no unbounded growth

        inline std::mutex& Mutex()
        {
            static std::mutex m;
            return m;
        }

        inline std::deque<ConsoleLine>& Lines()
        {
            static std::deque<ConsoleLine> lines;
            return lines;
        }

        inline std::atomic<uint64_t>& NextId()
        {
            static std::atomic<uint64_t> id{ 1 };
            return id;
        }
    }

    inline void Push(const std::string& type, const std::string& message)
    {
        std::lock_guard<std::mutex> lock(detail::Mutex());
        auto& lines = detail::Lines();
        if (lines.size() >= detail::kMaxLines)
            lines.pop_front();
        lines.push_back(ConsoleLine{ detail::NextId().fetch_add(1), type, message });
    }

    inline std::vector<ConsoleLine> Snapshot()
    {
        std::lock_guard<std::mutex> lock(detail::Mutex());
        auto& lines = detail::Lines();
        return std::vector<ConsoleLine>(lines.begin(), lines.end());
    }

    // Removes exactly one line by its stable id -- a no-op if it already scrolled
    // out of the bounded buffer. Used by the GUI's per-line delete button.
    inline void Remove(uint64_t id)
    {
        std::lock_guard<std::mutex> lock(detail::Mutex());
        auto& lines = detail::Lines();
        for (auto it = lines.begin(); it != lines.end(); ++it)
        {
            if (it->id == id)
            {
                lines.erase(it);
                return;
            }
        }
    }

    inline void Clear()
    {
        std::lock_guard<std::mutex> lock(detail::Mutex());
        detail::Lines().clear();
    }
}
