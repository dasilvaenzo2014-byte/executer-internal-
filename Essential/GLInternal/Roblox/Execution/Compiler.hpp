#pragma once

#include <string>
#include <string_view>
#include <vector>
#include <cstring>

#include "Luau/Compiler.h"
#include "Luau/BytecodeBuilder.h"
#include "Luau/BytecodeUtils.h"
#include "Zstd/xxhash.h"
#include "Zstd/zstd.h"
#include "../Offsets.hpp"

class GLBytecodeEncoder : public Luau::BytecodeEncoder
{
public:
    void encode(uint32_t* data, size_t size) override
    {
        for (size_t i = 0; i < size;)
        {
            auto& opCode = *reinterpret_cast<uint8_t*>(data + i);
            i += Luau::getOpLength(LuauOpcode(opCode));
            opCode *= static_cast<uint8_t>(Offsets::Bytecode::OpcodeWireMultiplier);
        }
    }
};

namespace LuauCompiler
{
    inline std::string ZstdCompress(std::string_view bytecode)
    {
        const size_t maxSize = ZSTD_compressBound(bytecode.size());
        std::vector<char> buffer(maxSize + 8);

        std::memcpy(buffer.data(), "RSB1", 4);
        const uint32_t rawSize = static_cast<uint32_t>(bytecode.size());
        std::memcpy(buffer.data() + 4, &rawSize, sizeof(rawSize));

        const size_t compressedSize = ZSTD_compress(buffer.data() + 8, maxSize, bytecode.data(), rawSize, ZSTD_maxCLevel());
        if (ZSTD_isError(compressedSize))
            return "";

        const size_t finalSize = compressedSize + 8;
        const auto hashKey = XXH32(buffer.data(), finalSize, 42u);
        const auto bytes = reinterpret_cast<const uint8_t*>(&hashKey);

        // XORs the whole buffer, header included, from index 0 — matches Roblox's own
        // LuaDeserializer, which recovers the hash key by XORing the first 4 received
        // bytes against the literal "RSB1" magic and subtracting i*41 (i.e. it expects
        // the header itself to have been obfuscated the same way). Verified against
        // Roblox's LuaSerializer::serialize/LuaDeserializer::deserialize source (2017
        // leak, pastebin.com/yTzbmYyc) — not confirmed against the current build.
        for (size_t i = 0; i < finalSize; ++i)
            buffer[i] ^= bytes[i % 4] + static_cast<uint8_t>(i * 41u);

        return std::string(buffer.data(), finalSize);
    }

    inline std::string Compile(const std::string& source)
    {
        GLBytecodeEncoder encoder;

        static const char* mutableGlobals[] = {
            "Game",
            "Workspace",
            "game",
            "plugin",
            "script",
            "shared",
            "workspace",
            "_G",
            nullptr
        };

        Luau::CompileOptions options;
        options.optimizationLevel = 1;
        options.debugLevel = 1;
        options.vectorLib = "Vector3";
        options.vectorCtor = "new";
        options.vectorType = "Vector3";
        options.mutableGlobals = mutableGlobals;

        return Luau::compile(source, options, { true, true }, &encoder);
    }

    inline std::string CompileAndCompress(const std::string& source)
    {
        std::string bytecode = Compile(source);
        if (bytecode.empty() || bytecode[0] == 0)
            return bytecode;
        return ZstdCompress(bytecode);
    }
}
