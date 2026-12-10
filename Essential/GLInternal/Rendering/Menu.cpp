#include "Menu.hpp"
#include "../Roblox/Execution/Execution.hpp"
#include "../Roblox/Environment/GameConsole.hpp"

#include "imgui/imgui.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>

namespace Menu
{
    std::atomic<bool> g_open{ false };
    std::atomic<bool> g_luaReady{ false };

    static char s_scriptBuf[1024 * 64]{};
    static char s_statusMsg[256]{ "Waiting for Roblox game..." };
    static char s_consoleFilter[128]{};
    static bool s_consoleAutoScroll = true;

    static ImVec4 ConsoleLineColor(const std::string& type)
    {
        if (type == "MessageError")   return { 0.97f, 0.36f, 0.38f, 1.0f };
        if (type == "MessageWarning") return { 0.97f, 0.78f, 0.30f, 1.0f };
        if (type == "MessageInfo")    return { 0.40f, 0.72f, 0.98f, 1.0f };
        return { 0.86f, 0.86f, 0.88f, 1.0f }; // MessageOutput / anything else
    }

    static const char* ConsoleLineTag(const std::string& type)
    {
        if (type == "MessageError")   return "ERROR";
        if (type == "MessageWarning") return "WARN";
        if (type == "MessageInfo")    return "INFO";
        return "OUT";
    }

    static bool CaseInsensitiveContains(const std::string& haystack, const std::string& needle)
    {
        if (needle.empty())
            return true;
        auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
            [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
        return it != haystack.end();
    }

    // Live mirror of Roblox's own Developer Console (via LogService.MessageOut, see
    // Environment.cpp's bootstrap) -- so a UNC test script's pass/fail lines show up
    // in-game without alt-tabbing to the real console. Each line has its own small
    // "x" to delete just that one entry (e.g. a stray print("hi")) instead of only
    // being able to wipe the whole thing with Clear.
    static void RenderGameConsole(const ImGuiIO& io)
    {
        ImGui::SetNextWindowSize({ 640.0f, 440.0f }, ImGuiCond_Once);
        ImGui::SetNextWindowPos(
            { io.DisplaySize.x * 0.5f + 310.0f, io.DisplaySize.y * 0.5f },
            ImGuiCond_Once, { 0.5f, 0.5f });

        if (!ImGui::Begin("GL Console  -  Roblox LogService", nullptr, ImGuiWindowFlags_NoCollapse))
        {
            ImGui::End();
            return;
        }

        std::vector<GameConsole::ConsoleLine> lines = GameConsole::Snapshot();

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.18f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72f, 0.22f, 0.24f, 1.0f));
        if (ImGui::Button("Clear all"))
            GameConsole::Clear();
        ImGui::PopStyleColor(2);
        ImGui::SameLine();
        ImGui::Checkbox("Auto-scroll", &s_consoleAutoScroll);
        ImGui::SameLine();
        ImGui::TextDisabled("(%zu line%s)", lines.size(), lines.size() == 1 ? "" : "s");

        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##filter", "filter (e.g. 'failed')", s_consoleFilter, sizeof(s_consoleFilter));

        ImGui::Separator();
        ImGui::Spacing();

        const float deleteBtnWidth = 22.0f;
        uint64_t pendingDelete = 0;

        ImGui::BeginChild("##console_scroll", { 0.0f, 0.0f }, false, ImGuiWindowFlags_HorizontalScrollbar);
        for (const auto& line : lines)
        {
            if (s_consoleFilter[0] != '\0' &&
                !CaseInsensitiveContains(line.message, s_consoleFilter) &&
                !CaseInsensitiveContains(line.type, s_consoleFilter))
                continue;

            ImGui::PushID(static_cast<int>(line.id));

            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.35f, 0.35f, 0.35f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.95f, 0.35f, 0.35f, 0.55f));
            if (ImGui::Button("x", { deleteBtnWidth, 0.0f }))
                pendingDelete = line.id;
            ImGui::PopStyleColor(3);

            ImGui::SameLine();
            ImVec4 tagColor = ConsoleLineColor(line.type);
            ImGui::TextColored(tagColor, "[%s]", ConsoleLineTag(line.type));
            ImGui::SameLine();
            ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX());
            ImGui::TextUnformatted(line.message.c_str());
            ImGui::PopTextWrapPos();

            ImGui::PopID();
        }
        if (pendingDelete)
            GameConsole::Remove(pendingDelete);

        if (s_consoleAutoScroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f)
            ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();

        ImGui::End();
    }

    void Render()
    {
        const ImGuiIO& io = ImGui::GetIO();

        // Centre the window on first use; user can drag it after.
        ImGui::SetNextWindowSize({ 580.0f, 420.0f }, ImGuiCond_Once);
        ImGui::SetNextWindowPos(
            { io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f },
            ImGuiCond_Once, { 0.5f, 0.5f });

        ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoScrollbar;

        // ImGui needs a bool* — sync the atomic through a local.
        bool openLocal = g_open.load();
        if (!ImGui::Begin("GL Internal  |  Right Shift to close", &openLocal, flags))
        {
            g_open.store(openLocal);
            ImGui::End();
            return;
        }

        // --- Status bar ---
        ImVec4 statusColor = g_luaReady.load()
            ? ImVec4(0.2f, 0.9f, 0.3f, 1.0f)
            : ImVec4(1.0f, 0.6f, 0.1f, 1.0f);
        ImGui::TextColored(statusColor, g_luaReady.load()
            ? "Luau: Ready"
            : "Luau: Waiting for game...");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 90.0f);
        ImGui::TextDisabled("v1.0  GL");

        ImGui::Separator();

        // --- Script editor ---
        float editorHeight = ImGui::GetContentRegionAvail().y - 36.0f;
        ImGui::InputTextMultiline(
            "##script",
            s_scriptBuf, sizeof(s_scriptBuf),
            { -1.0f, editorHeight },
            ImGuiInputTextFlags_AllowTabInput);

        ImGui::Spacing();

        // --- Bottom row ---
        bool canExecute = g_luaReady.load();

        if (!canExecute)
            ImGui::BeginDisabled();

        if (ImGui::Button("Execute", { 100.0f, 24.0f }))
        {
            std::string script(s_scriptBuf);
            if (!script.empty())
                Execution::QueueScript(script);
        }

        if (!canExecute)
            ImGui::EndDisabled();

        ImGui::SameLine();
        if (ImGui::Button("Clear", { 70.0f, 24.0f }))
            std::memset(s_scriptBuf, 0, sizeof(s_scriptBuf));

        ImGui::SameLine();
        ImGui::TextDisabled("(Right Shift = toggle)");

        g_open.store(openLocal);
        ImGui::End();

        if (openLocal)
            RenderGameConsole(io);
    }
}
