#include "Drawing.hpp"
#include "imgui/imgui.h"

#include <cmath>
#include <mutex>
#include <unordered_map>

namespace Drawing
{
    namespace
    {
        struct Object
        {
            Type type;
            bool visible = false; // matches the real Drawing lib: new objects start invisible

            float r = 1.0f, g = 1.0f, b = 1.0f; // Color, 0..1
            float transparency = 1.0f;          // 1 = opaque, 0 = invisible (matches Roblox/sUNC Drawing lib)
            float thickness = 1.0f;              // Line/Circle/Square/Quad/Triangle outline width
            float zindex = 0.0f;                 // stored only; this renderer draws in map-iteration order
            bool  filled = false;                // Square/Circle/Quad/Triangle

            // Line
            float fromX = 0, fromY = 0, toX = 0, toY = 0;

            // Square / Circle / Text / Image position (top-left for
            // Square/Image, center for Circle/Text)
            float posX = 0, posY = 0;

            // Square / Image size (Vector2); NOT used for Text (see textSize)
            float sizeX = 0, sizeY = 0;

            // Circle
            float radius = 5.0f;
            float numSides = 32.0f; // stored only -- ImGui's circle is already smooth

            // Quad (A,B,C,D) / Triangle (A,B,C)
            float aX = 0, aY = 0, bX = 0, bY = 0, cX = 0, cY = 0, dX = 0, dY = 0;

            // Text
            std::string text;
            float textSize = 13.0f; // font size in px -- Text.Size is a plain number, not Vector2
            bool  center = false;
            bool  outline = false;
            float outlineR = 0, outlineG = 0, outlineB = 0;
            std::string font;
            int   fontId = 0; // 0=UI, 1=System, 2=Plex, 3=Monospace

            // Image
            std::string imageData; // stored only, never decoded -- see header note
            float rounding = 0.0f;
        };

        std::mutex g_Mutex;
        std::unordered_map<uint64_t, Object> g_Objects;
        uint64_t g_NextId = 1;

        Object* Find(uint64_t id)
        {
            auto it = g_Objects.find(id);
            return it == g_Objects.end() ? nullptr : &it->second;
        }
    }

    uint64_t Create(Type type)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        uint64_t id = g_NextId++;
        Object o{};
        o.type = type;
        if (type == Type::Circle)
            o.thickness = 1.0f;
        g_Objects.emplace(id, o);
        return id;
    }

    void Destroy(uint64_t id)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        g_Objects.erase(id);
    }

    void ClearAll()
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        g_Objects.clear();
    }

    bool GetType(uint64_t id, Type& out)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        out = o->type;
        return true;
    }

    bool Exists(uint64_t id)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        return Find(id) != nullptr;
    }

    bool GetTextBounds(uint64_t id, float& w, float& h)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o || o->type != Type::Text)
            return false;
        // Deliberately NOT calling ImGui::CalcTextSize/GetFontSize here:
        // this can be read from the Lua/game thread (a script doing
        // `local w,h = obj.TextBounds`), while ImGui's font/context state is
        // only safe to touch from the render thread during Present (see
        // RenderAll) -- calling into it from another thread risks exactly
        // the class of cross-thread bug this project already hit once this
        // session. A rough estimate instead: proportional fonts average
        // close to half their point size in glyph width.
        w = static_cast<float>(o->text.size()) * o->textSize * 0.5f;
        h = o->textSize;
        return true;
    }

    bool SetBool(uint64_t id, const char* prop, bool v)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Visible")      { o->visible = v; return true; }
        if (p == "Filled")       { o->filled = v;  return true; }
        if (p == "Center")       { o->center = v;  return true; }
        if (p == "Outline")      { o->outline = v; return true; }
        return false;
    }

    bool GetBool(uint64_t id, const char* prop, bool& out)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Visible")      { out = o->visible; return true; }
        if (p == "Filled")       { out = o->filled;  return true; }
        if (p == "Center")       { out = o->center;  return true; }
        if (p == "Outline")      { out = o->outline; return true; }
        return false;
    }

    bool SetFloat(uint64_t id, const char* prop, float v)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Transparency") { o->transparency = v; return true; }
        if (p == "Thickness")    { o->thickness = v;     return true; }
        if (p == "ZIndex")       { o->zindex = v;        return true; }
        if (p == "Radius")       { o->radius = v;        return true; }
        if (p == "NumSides")     { o->numSides = v;      return true; }
        if (p == "Rounding")     { o->rounding = v;       return true; }
        if (p == "Font" && o->type == Type::Text) { o->fontId = static_cast<int>(v); return true; }
        // Size is ambiguous: a plain number for Text (font size), a Vector2
        // for everything else (handled in SetVec2 instead).
        if (p == "Size" && o->type == Type::Text) { o->textSize = v; return true; }
        return false;
    }

    bool GetFloat(uint64_t id, const char* prop, float& out)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Transparency") { out = o->transparency; return true; }
        if (p == "Thickness")    { out = o->thickness;     return true; }
        if (p == "ZIndex")       { out = o->zindex;        return true; }
        if (p == "Radius")       { out = o->radius;        return true; }
        if (p == "NumSides")     { out = o->numSides;      return true; }
        if (p == "Rounding")     { out = o->rounding;       return true; }
        if (p == "Font" && o->type == Type::Text) { out = static_cast<float>(o->fontId); return true; }
        if (p == "Size" && o->type == Type::Text) { out = o->textSize; return true; }
        return false;
    }

    bool SetVec2(uint64_t id, const char* prop, float x, float y)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "From")     { o->fromX = x; o->fromY = y; return true; }
        if (p == "To")       { o->toX = x;   o->toY = y;   return true; }
        if (p == "Position") { o->posX = x;  o->posY = y;  return true; }
        if (p == "Size" && o->type != Type::Text) { o->sizeX = x; o->sizeY = y; return true; }
        if (p == "PointA")   { o->aX = x; o->aY = y; return true; }
        if (p == "PointB")   { o->bX = x; o->bY = y; return true; }
        if (p == "PointC")   { o->cX = x; o->cY = y; return true; }
        if (p == "PointD")   { o->dX = x; o->dY = y; return true; }
        return false;
    }

    bool GetVec2(uint64_t id, const char* prop, float& x, float& y)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "From")     { x = o->fromX; y = o->fromY; return true; }
        if (p == "To")       { x = o->toX;   y = o->toY;   return true; }
        if (p == "Position") { x = o->posX;  y = o->posY;  return true; }
        if (p == "Size" && o->type != Type::Text) { x = o->sizeX; y = o->sizeY; return true; }
        if (p == "PointA")   { x = o->aX; y = o->aY; return true; }
        if (p == "PointB")   { x = o->bX; y = o->bY; return true; }
        if (p == "PointC")   { x = o->cX; y = o->cY; return true; }
        if (p == "PointD")   { x = o->dX; y = o->dY; return true; }
        return false;
    }

    bool SetColor(uint64_t id, const char* prop, float r, float g, float b)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Color")        { o->r = r; o->g = g; o->b = b; return true; }
        if (p == "OutlineColor") { o->outlineR = r; o->outlineG = g; o->outlineB = b; return true; }
        return false;
    }

    bool GetColor(uint64_t id, const char* prop, float& r, float& g, float& b)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Color")        { r = o->r; g = o->g; b = o->b; return true; }
        if (p == "OutlineColor") { r = o->outlineR; g = o->outlineG; b = o->outlineB; return true; }
        return false;
    }

    bool SetString(uint64_t id, const char* prop, const char* s, size_t len)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Text")  { o->text.assign(s, len);      return true; }
        if (p == "Font")  { o->font.assign(s, len);      return true; }
        if (p == "Data")  { o->imageData.assign(s, len); return true; }
        return false;
    }

    bool GetString(uint64_t id, const char* prop, std::string& out)
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        Object* o = Find(id);
        if (!o) return false;
        std::string p = prop;
        if (p == "Text")  { out = o->text;      return true; }
        if (p == "Font")  { out = o->font;      return true; }
        if (p == "Data")  { out = o->imageData; return true; }
        return false;
    }

    void RenderAll()
    {
        std::lock_guard<std::mutex> lock(g_Mutex);
        if (g_Objects.empty())
            return;

        ImDrawList* dl = ImGui::GetBackgroundDrawList();

        for (auto& [id, o] : g_Objects)
        {
            if (!o.visible)
                continue;
            float alpha = o.transparency;
            if (alpha < 0.0f) alpha = 0.0f;
            if (alpha > 1.0f) alpha = 1.0f;
            if (alpha <= 0.0f)
                continue;
            const ImU32 col = ImGui::ColorConvertFloat4ToU32(ImVec4(o.r, o.g, o.b, alpha));

            switch (o.type)
            {
            case Type::Line:
                dl->AddLine(ImVec2(o.fromX, o.fromY), ImVec2(o.toX, o.toY), col, o.thickness);
                break;

            case Type::Square:
                if (o.filled)
                    dl->AddRectFilled(ImVec2(o.posX, o.posY), ImVec2(o.posX + o.sizeX, o.posY + o.sizeY), col, o.rounding);
                else
                    dl->AddRect(ImVec2(o.posX, o.posY), ImVec2(o.posX + o.sizeX, o.posY + o.sizeY), col, o.rounding, o.thickness);
                break;

            case Type::Circle:
                if (o.filled)
                    dl->AddCircleFilled(ImVec2(o.posX, o.posY), o.radius, col);
                else
                    dl->AddCircle(ImVec2(o.posX, o.posY), o.radius, col, 0, o.thickness);
                break;

            case Type::Quad:
                if (o.filled)
                {
                    dl->AddQuadFilled(ImVec2(o.aX, o.aY), ImVec2(o.bX, o.bY), ImVec2(o.cX, o.cY), ImVec2(o.dX, o.dY), col);
                }
                else
                {
                    dl->AddQuad(ImVec2(o.aX, o.aY), ImVec2(o.bX, o.bY), ImVec2(o.cX, o.cY), ImVec2(o.dX, o.dY), col, o.thickness);
                }
                break;

            case Type::Triangle:
                if (o.filled)
                    dl->AddTriangleFilled(ImVec2(o.aX, o.aY), ImVec2(o.bX, o.bY), ImVec2(o.cX, o.cY), col);
                else
                    dl->AddTriangle(ImVec2(o.aX, o.aY), ImVec2(o.bX, o.bY), ImVec2(o.cX, o.cY), col, o.thickness);
                break;

            case Type::Text:
                if (!o.text.empty())
                {
                    ImVec2 pos(o.posX, o.posY);
                    const float scale = o.textSize / ImGui::GetFontSize();
                    const ImVec2 sz = ImGui::CalcTextSize(o.text.c_str());
                    const ImVec2 scaledSz(sz.x * scale, sz.y * scale);
                    if (o.center)
                    {
                        pos.x -= scaledSz.x * 0.5f;
                        pos.y -= scaledSz.y * 0.5f;
                    }
                    if (o.outline)
                    {
                        const ImU32 oc = ImGui::ColorConvertFloat4ToU32(ImVec4(o.outlineR, o.outlineG, o.outlineB, alpha));
                        static const ImVec2 kOffsets[4] = { {-1,0}, {1,0}, {0,-1}, {0,1} };
                        for (const ImVec2& off : kOffsets)
                            dl->AddText(nullptr, o.textSize, ImVec2(pos.x + off.x, pos.y + off.y), oc, o.text.c_str());
                    }
                    dl->AddText(nullptr, o.textSize, pos, col, o.text.c_str());
                }
                break;

            case Type::Image:
                // No asset-decode pipeline (see header note): a visible
                // placeholder rectangle instead of silently drawing nothing.
                dl->AddRect(ImVec2(o.posX, o.posY), ImVec2(o.posX + o.sizeX, o.posY + o.sizeY), col, o.rounding, o.thickness > 0 ? o.thickness : 1.0f);
                break;
            }
        }
    }
}
