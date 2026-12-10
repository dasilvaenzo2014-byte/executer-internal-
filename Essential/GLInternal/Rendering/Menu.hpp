#pragma once
#include <atomic>

namespace Menu
{
    extern std::atomic<bool> g_open;
    extern std::atomic<bool> g_luaReady;

    void Render();
}
