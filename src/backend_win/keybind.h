#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef ASB_BUILDING_DLL
#define ASB_KEYBIND_API __declspec(dllexport)
#else
#define ASB_KEYBIND_API
#endif

enum {
    ASB_KEYBIND_CTRL = 1,
    ASB_KEYBIND_SHIFT = 2,
    ASB_KEYBIND_ALT = 4,
    ASB_KEYBIND_WIN = 8
};

typedef struct AsbKeybind {
    BYTE mods;
    BYTE keys[2];
    BYTE count;
} AsbKeybind;

#define ASB_KEYBIND_PALETTE_DEFAULT { ASB_KEYBIND_CTRL, { VK_OEM_1, 'P' }, 2 }
#define ASB_KEYBIND_TEXT_CAPACITY 64

ASB_KEYBIND_API BOOL asb_keybind_valid(const AsbKeybind *binding);

/* JSON integer, from least to most significant byte: mods, key 1, key 2
 * (zero for a single key), count. Pack returns zero for an invalid binding. */
ASB_KEYBIND_API int asb_keybind_pack(const AsbKeybind *binding);
ASB_KEYBIND_API BOOL asb_keybind_unpack(int packed, AsbKeybind *out);

/* ASCII tokens joined by '+', with fixed US names for OEM keys. Capacity
 * includes the terminator. Parse and unpack leave out untouched on failure. */
ASB_KEYBIND_API BOOL asb_keybind_format(const AsbKeybind *binding, char *out, size_t capacity);
ASB_KEYBIND_API BOOL asb_keybind_parse(const char *text, AsbKeybind *out);

typedef enum AsbKeybindResult {
    ASB_KEYBIND_PASS,
    ASB_KEYBIND_HOLD,
    ASB_KEYBIND_MATCH,
    ASB_KEYBIND_REPLAY
} AsbKeybindResult;

typedef struct AsbKeybindMatcher {
    BYTE replay_vk; /* Original held key when feed returns REPLAY. */
    AsbKeybind pending;
    BYTE key_state[256];
} AsbKeybindMatcher;

/* Zero-initialize per input stream and feed each key event. mods is the
 * current modifier mask. PASS forwards the event, HOLD consumes it, and
 * MATCH consumes it and fires the shortcut. On REPLAY, forward the original
 * held key-down (identified by replay_vk), then forward the current event. */
ASB_KEYBIND_API AsbKeybindResult asb_keybind_feed(AsbKeybindMatcher *matcher,
    const AsbKeybind *binding, UINT vk, BOOL up, BYTE mods);

#undef ASB_KEYBIND_API

#ifdef __cplusplus
}
#endif
