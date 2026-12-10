#pragma once
#include <cstdint>
#include <string>

// Storage + rendering for a "Drawing" library covering the full set of
// object types public executors expose (Drawing.new("Square"), etc.):
// Line, Square, Circle, Quad, Triangle, Text, Image. Deliberately knows
// nothing about Lua/TValue/lua_State -- the Lua binding lives in
// Environment.cpp and talks to this module only through these plain,
// thread-safe accessors, so this file only ever needs <mutex>/ImGui.
//
// Image is stored but not textured: there is no asset-decode pipeline here
// (loading .Data as a real bitmap would need a Roblox asset-fetch/decode
// path this project doesn't have), so an Image object renders as a plain
// filled rectangle at its Position/Size -- a visible placeholder, not a
// silent no-op, but not a real picture either.
namespace Drawing
{
    enum class Type { Line, Square, Circle, Quad, Triangle, Text, Image };

    // Returns 0 on an unrecognized type.
    uint64_t Create(Type type);
    void     Destroy(uint64_t id);
    void     ClearAll(); // cleardrawcache(): destroys every object at once
    bool     GetType(uint64_t id, Type& out);
    bool     Exists(uint64_t id); // same as GetType(id, dummy), spelled out for __OBJECT_EXISTS/isrenderobj

    // Text only: read-only, computed from the stored Text/Size (font size)
    // the same way RenderAll() scales them -- not a stored field.
    bool GetTextBounds(uint64_t id, float& w, float& h);

    bool SetBool(uint64_t id, const char* prop, bool v);
    bool GetBool(uint64_t id, const char* prop, bool& out);

    // Also used for Text.Size (font size) and Image/Circle.Rounding, which
    // are plain numbers, not Vector2s -- see the ambiguity note on Size in
    // Drawing.cpp's dispatch.
    bool SetFloat(uint64_t id, const char* prop, float v);
    bool GetFloat(uint64_t id, const char* prop, float& out);

    // X/Y pair -- Position, Size (Square/Image/Quad corners), From, To,
    // PointA/B/C/D.
    bool SetVec2(uint64_t id, const char* prop, float x, float y);
    bool GetVec2(uint64_t id, const char* prop, float& x, float& y);

    // R/G/B as 0..1 floats -- Color, OutlineColor.
    bool SetColor(uint64_t id, const char* prop, float r, float g, float b);
    bool GetColor(uint64_t id, const char* prop, float& r, float& g, float& b);

    // Text.Text, Image.Data (opaque, never decoded), Text.Font (stored as a
    // name string even though real Drawing uses an enum/int -- scripts that
    // just assign Drawing.Fonts.*-style values will still round-trip through
    // SetString/GetString fine since this module never interprets it).
    bool SetString(uint64_t id, const char* prop, const char* s, size_t len);
    bool GetString(uint64_t id, const char* prop, std::string& out);

    // Called every frame from D3DHook's Present hook, regardless of whether
    // the script menu itself is open -- that's the whole point of an ESP
    // overlay. Draws every Visible object via ImGui's background draw list.
    void RenderAll();
}
