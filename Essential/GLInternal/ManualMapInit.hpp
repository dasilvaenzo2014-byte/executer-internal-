#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

// Hyperion-safe attach for manual-mapped images: PEB LDR insert, whitelist, deferred init thread.
void GlInternalRequestAttach(HMODULE module);