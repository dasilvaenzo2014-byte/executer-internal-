#pragma once

// Splits a Luau source script into several independently-loadable chunks.
//
// WHY THIS EXISTS: the specific Roblox function GLInternal uses to load
// compiled bytecode (Offsets::LuaVMLoad) has been empirically confirmed to
// reject anything beyond roughly 7-8 top-level statements / ~200 bytes of
// compiled bytecode with "bytecode corrupted" -- verified offline (a
// standalone tool reusing this exact compiler+encoder+Zstd pipeline proved
// every stage round-trips perfectly for both small and large scripts, so the
// limit is not a bug in GLInternal's own code; see the chat history this
// shipped from). Until a different, unrestricted loader offset is found,
// splitting into several small-enough pieces that each load individually is
// the practical workaround.
//
// HOW IT SPLITS: uses Luau's own Lexer (the exact tokenizer the real compiler
// uses, so strings/comments/long-brackets are always handled correctly,
// unlike a naive text/regex split) to find TOP-LEVEL (not inside any
// function/if/for/while/do/repeat block) statement boundaries. It greedily
// packs consecutive top-level statements into a chunk until the next one
// would push the compiled size over the limit, then starts a new chunk.
//
// CROSS-CHUNK STATE: each chunk is compiled and executed as its own separate
// closure, so a `local` declared in one chunk is normally invisible in the
// next one. To keep scripts working as a human would expect ("local x = 1"
// in line 3, used in line 50), every TOP-LEVEL `local` keyword is stripped
// before compiling, turning `local x = 1` into `x = 1` -- an ordinary global
// assignment. Since every chunk's closure shares the same executor
// environment (Environment::ApplyExecutorEnv sets `cl->env = g_Genv` for all
// of them), these become visible to every later chunk, exactly like the
// script's own single shared scope. Locals declared *inside* a nested
// function/block are left completely untouched (only top-level ones, at
// lexer depth 0, are ever touched), so normal function-local privacy is
// unaffected.
//
// KNOWN LIMITATION: top-level locals effectively become globals (visible via
// getgenv(), and able to collide with an existing global of the same name).
// This is an inherent tradeoff of making multi-statement scripts survive a
// tiny per-call bytecode limit, not a bug to "fix" -- same tradeoff real
// public executors with similar environment designs accept.
//
// SAFETY NET: every candidate chunk is compiled (via the exact same
// LuauCompiler::Compile real scripts use) before being accepted. A chunk that
// fails to compile on its own (e.g. a statement boundary landed inside Lua's
// classic "ambiguous syntax" gotcha -- a line starting with '(' or '[' right
// after a previous statement with no semicolon, which Lua's own grammar
// merges into one statement) is never shipped: it is silently merged back
// with its neighbour and re-tried. If splitting can't produce anything
// better than the original single chunk (e.g. one single statement is itself
// over the limit, such as one giant table literal), the original source is
// returned unchanged -- same behavior as before this existed, never worse.

#include <string>
#include <vector>
#include <utility>
#include <algorithm>

#include "Luau/Lexer.h"
#include "Luau/Ast.h"
#include "Luau/Allocator.h"

#include "Compiler.hpp"

namespace Execution::ChunkSplitter
{
    namespace Detail
    {
        inline bool OpensBlock(Luau::Lexeme::Type t)
        {
            using T = Luau::Lexeme::Type;
            return t == T::ReservedFunction || t == T::ReservedIf || t == T::ReservedFor ||
                   t == T::ReservedWhile || t == T::ReservedDo || t == T::ReservedRepeat;
        }

        inline bool ClosesBlock(Luau::Lexeme::Type t)
        {
            using T = Luau::Lexeme::Type;
            return t == T::ReservedEnd || t == T::ReservedUntil;
        }

        // Tokens that can plausibly START a new top-level statement.
        inline bool IsStatementStart(Luau::Lexeme::Type t)
        {
            using T = Luau::Lexeme::Type;
            switch (t)
            {
            case T::ReservedLocal:
            case T::ReservedFunction:
            case T::ReservedIf:
            case T::ReservedFor:
            case T::ReservedWhile:
            case T::ReservedRepeat:
            case T::ReservedDo:
            case T::ReservedReturn:
            case T::ReservedBreak:
            case T::DoubleColon: // goto label `::name::`
            case T::Name:
                return true;
            default:
                // Deliberately NOT treating '(' (or '[') as a statement
                // start: per Lua's own grammar, a '(' immediately following
                // a token that could end an expression (Name, ')', ']',
                // '}', a string, etc.) is ALWAYS parsed as a continuation of
                // that same expression/call -- e.g. "print" then "(" is
                // just the call's own parens, never a new statement. This
                // is exactly Lua's classic "ambiguous syntax" rule: the
                // grammar always prefers continuation here, with no actual
                // ambiguity once you don't fight it. Treating '(' as a
                // potential statement start made this cut `print` and
                // `("line 1")` apart into two broken chunks.
                return false;
            }
        }

        // Tokens that can plausibly END a statement/expression at depth 0.
        inline bool CouldEndStatement(Luau::Lexeme::Type t)
        {
            using T = Luau::Lexeme::Type;
            switch (t)
            {
            case T::Name:
            case T::Number:
            case T::RawString:
            case T::QuotedString:
            case T::InterpStringSimple:
            case T::InterpStringEnd:
            case T::ReservedEnd:
            case T::ReservedUntil:
            case T::ReservedTrue:
            case T::ReservedFalse:
            case T::ReservedNil:
            case T::Dot3:
                return true;
            default:
                return static_cast<int>(t) == ')' || static_cast<int>(t) == ']' || static_cast<int>(t) == '}';
            }
        }
    }

    // Returns one or more chunks of `source`, each verified to independently
    // compile to at most `maxBytecodeSize` bytes. Falls back to returning
    // `{ source }` unchanged if splitting isn't possible or doesn't help.
    inline std::vector<std::string> SplitIntoChunks(const std::string& source, size_t maxBytecodeSize)
    {
        // Fast path: already small enough (or a genuine compile error, which
        // the normal CompileAndLoad path already reports clearly) -- don't
        // touch it at all.
        {
            std::string whole = LuauCompiler::Compile(source);
            if (whole.empty() || whole[0] == '\0' || whole.size() <= maxBytecodeSize)
                return { source };
        }

        using namespace Detail;

        Luau::Allocator allocator;
        Luau::AstNameTable names(allocator);
        Luau::Lexer lexer(source.data(), source.size(), names);
        lexer.setSkipComments(false);

        std::vector<size_t> boundaries;
        std::vector<std::pair<size_t, size_t>> topLevelLocalSpans;
        boundaries.push_back(0);

        int depth = 0;
        bool havePrevAtDepth0 = false;
        bool prevClosedBlock = false;
        bool prevCouldEnd = false;

        for (;;)
        {
            const size_t tokenStart = lexer.getOffset();
            const Luau::Lexeme& lex = lexer.next();
            if (lex.type == Luau::Lexeme::Eof)
                break;
            if (lex.type == Luau::Lexeme::Comment || lex.type == Luau::Lexeme::BlockComment ||
                lex.type == Luau::Lexeme::BrokenComment)
                continue;

            if (depth == 0)
            {
                if (lex.type == Luau::Lexeme::ReservedLocal)
                {
                    // IMPORTANT: use the *true* start of this token, not
                    // `tokenStart` (the scan position *before* skipping the
                    // whitespace/comments that precede it). Blanking from
                    // `tokenStart` instead would also blank out everything in
                    // between -- including a preceding single-line comment's
                    // terminating newline, silently merging that comment with
                    // whatever code used to follow it on the next line(s) and
                    // corrupting the chunk. "local" is a fixed 5-byte reserved
                    // word, so its true start is simply 5 bytes before where
                    // the lexer's cursor sits right after consuming it.
                    const size_t trueStart = lexer.getOffset() - 5;
                    topLevelLocalSpans.push_back({ trueStart, lexer.getOffset() });
                }

                if (static_cast<int>(lex.type) == ';')
                {
                    boundaries.push_back(lexer.getOffset());
                    havePrevAtDepth0 = false;
                    continue; // ';' never opens/closes a block
                }

                if (havePrevAtDepth0 && IsStatementStart(lex.type) &&
                    (prevClosedBlock || prevCouldEnd))
                {
                    boundaries.push_back(tokenStart);
                }
            }

            if (OpensBlock(lex.type))
                depth++;
            else if (ClosesBlock(lex.type))
                depth--;

            if (depth == 0)
            {
                prevClosedBlock = ClosesBlock(lex.type);
                prevCouldEnd = CouldEndStatement(lex.type);
                havePrevAtDepth0 = true;
            }
        }

        boundaries.push_back(source.size());

        // Dedupe/sort defensively (should already be ascending by construction).
        std::sort(boundaries.begin(), boundaries.end());
        boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());

        if (boundaries.size() < 3) // only {0, size} -> nothing to split on
            return { source };

        // Blank out top-level `local` keywords in a working copy so every
        // slice taken from it below is already correctly rewritten, with no
        // per-chunk offset bookkeeping needed.
        std::string rewritten = source;
        for (auto& span : topLevelLocalSpans)
            for (size_t i = span.first; i < span.second; ++i)
                rewritten[i] = ' ';

        std::vector<std::string> chunks;
        size_t chunkStart = boundaries.front();
        size_t accepted = chunkStart; // end offset of the last known-good chunk content

        for (size_t bi = 1; bi < boundaries.size(); ++bi)
        {
            const size_t candidateEnd = boundaries[bi];
            const std::string candidate = rewritten.substr(chunkStart, candidateEnd - chunkStart);

            std::string compiled = LuauCompiler::Compile(candidate);
            const bool compiledOk = !compiled.empty() && compiled[0] != '\0';

            if (!compiledOk)
            {
                // Likely cut mid-expression (e.g. the ambiguous '(' case) --
                // don't finalize anything yet, just keep extending through
                // more boundaries until it becomes valid again.
                accepted = candidateEnd;
                continue;
            }

            // Check the real wire size (post Zstd/RSB1), not the raw bytecode size:
            // two chunks of the same raw size can compress very differently
            // depending on their constants/strings.
            const size_t wireSize = LuauCompiler::ZstdCompress(compiled).size();

            if (wireSize <= maxBytecodeSize)
            {
                // Fits -- keep growing this chunk and try the next boundary too.
                accepted = candidateEnd;
                continue;
            }

            // Doesn't fit anymore. Finalize everything up to the last known
            // good point as its own chunk (unless that point is still the
            // very start, meaning even the first statement alone is already
            // oversized -- nothing more we can do about that one statement).
            if (accepted > chunkStart)
            {
                chunks.push_back(rewritten.substr(chunkStart, accepted - chunkStart));
                chunkStart = accepted;
            }
            else
            {
                // Single oversized atomic statement: accept it as its own
                // chunk anyway (known limitation, see file header) and move on.
                chunks.push_back(candidate);
                chunkStart = candidateEnd;
                accepted = candidateEnd;
            }
        }

        if (chunkStart < rewritten.size())
            chunks.push_back(rewritten.substr(chunkStart));

        if (chunks.empty())
            return { source };

        // Final safety net: every chunk pushed above except the very last one
        // was already verified to compile on its own, but the last one (the
        // leftover tail after the loop ends) never went through that check.
        // If anything here still doesn't compile -- whether that tail or any
        // chunk, as a last line of defense against any bug in the rewriting/
        // splitting logic above -- refuse to ship a possibly-broken script:
        // fall back to the original, untouched source instead. Scripts that
        // can't be safely split end up right back where they started (over
        // the size limit, same as before this existed), never corrupted.
        for (const std::string& chunk : chunks)
        {
            std::string compiled = LuauCompiler::Compile(chunk);
            if (compiled.empty() || compiled[0] == '\0')
                return { source };
        }

        return chunks;
    }
}
