#include "keybind.h"
#include <stdio.h>
#include <string.h>

typedef struct KeyName {
    BYTE code;
    const char *name;
} KeyName;

static const KeyName modifier_names[] = {
    { ASB_KEYBIND_CTRL, "Ctrl" }, { ASB_KEYBIND_SHIFT, "Shift" },
    { ASB_KEYBIND_ALT, "Alt" }, { ASB_KEYBIND_WIN, "Win" }
};

static const KeyName key_names[] = {
    { VK_BACK, "Backspace" }, { VK_TAB, "Tab" }, { VK_RETURN, "Enter" },
    { VK_PAUSE, "Pause" }, { VK_CAPITAL, "CapsLock" }, { VK_ESCAPE, "Esc" },
    { VK_SPACE, "Space" }, { VK_PRIOR, "PageUp" }, { VK_NEXT, "PageDown" },
    { VK_END, "End" }, { VK_HOME, "Home" }, { VK_LEFT, "Left" },
    { VK_UP, "Up" }, { VK_RIGHT, "Right" }, { VK_DOWN, "Down" },
    { VK_SNAPSHOT, "PrintScreen" }, { VK_INSERT, "Insert" }, { VK_DELETE, "Del" },
    { VK_APPS, "Menu" }, { VK_NUMLOCK, "NumLock" }, { VK_SCROLL, "ScrollLock" },
    { VK_MULTIPLY, "NumpadMultiply" }, { VK_ADD, "NumpadAdd" },
    { VK_SEPARATOR, "NumpadSeparator" }, { VK_SUBTRACT, "NumpadSubtract" },
    { VK_DECIMAL, "NumpadDecimal" }, { VK_DIVIDE, "NumpadDivide" },
    { VK_OEM_1, ";" }, { VK_OEM_PLUS, "=" }, { VK_OEM_COMMA, "," },
    { VK_OEM_MINUS, "-" }, { VK_OEM_PERIOD, "." }, { VK_OEM_2, "/" },
    { VK_OEM_3, "`" }, { VK_OEM_4, "[" }, { VK_OEM_5, "\\" },
    { VK_OEM_6, "]" }, { VK_OEM_7, "'" }, { VK_OEM_102, "OEM102" }
};

static BOOL key_valid(BYTE vk)
{
    return vk >= VK_BACK && vk < 0xff &&
        vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU &&
        vk != VK_LWIN && vk != VK_RWIN && !(vk >= VK_LSHIFT && vk <= VK_RMENU);
}

BOOL asb_keybind_valid(const AsbKeybind *binding)
{
    const unsigned required = ASB_KEYBIND_CTRL | ASB_KEYBIND_ALT | ASB_KEYBIND_WIN;
    const unsigned known = required | ASB_KEYBIND_SHIFT;
    if (!binding || !(binding->mods & required) || (binding->mods & ~known) ||
        binding->count < 1 || binding->count > 2) return FALSE;

    const unsigned ctrl_alt = ASB_KEYBIND_CTRL | ASB_KEYBIND_ALT;
    for (BYTE i = 0; i < binding->count; ++i) {
        BYTE vk = binding->keys[i];
        if (!key_valid(vk) || (vk == VK_DELETE && (binding->mods & ctrl_alt) == ctrl_alt))
            return FALSE;
    }
    return binding->count == 1 || binding->keys[0] != binding->keys[1];
}

int asb_keybind_pack(const AsbKeybind *binding)
{
    if (!asb_keybind_valid(binding)) return 0;
    int second = binding->count == 2 ? binding->keys[1] : 0;
    return binding->mods | (binding->keys[0] << 8) | (second << 16) | (binding->count << 24);
}

BOOL asb_keybind_unpack(int packed, AsbKeybind *out)
{
    unsigned bits = (unsigned)packed;
    AsbKeybind binding = { (BYTE)bits, { (BYTE)(bits >> 8), (BYTE)(bits >> 16) },
                          (BYTE)(bits >> 24) };
    if (!out || !asb_keybind_valid(&binding) || (binding.count == 1 && binding.keys[1]))
        return FALSE;
    *out = binding;
    return TRUE;
}

static const char *key_name(BYTE vk, char scratch[8])
{
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        scratch[0] = (char)vk;
        scratch[1] = '\0';
    } else if (vk >= VK_F1 && vk <= VK_F24) {
        snprintf(scratch, 8, "F%d", vk - VK_F1 + 1);
    } else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        snprintf(scratch, 8, "Numpad%d", vk - VK_NUMPAD0);
    } else {
        for (size_t i = 0; i < ARRAYSIZE(key_names); ++i)
            if (vk == key_names[i].code) return key_names[i].name;
        snprintf(scratch, 8, "VK_%02X", (unsigned)vk);
    }
    return scratch;
}

BOOL asb_keybind_format(const AsbKeybind *binding, char *out, size_t capacity)
{
    if (!out || !capacity || !asb_keybind_valid(binding)) return FALSE;

    const char *parts[6];
    char scratch[2][8];
    size_t count = 0, length = 0;
    for (size_t i = 0; i < ARRAYSIZE(modifier_names); ++i)
        if (binding->mods & modifier_names[i].code) parts[count++] = modifier_names[i].name;
    for (BYTE i = 0; i < binding->count; ++i)
        parts[count++] = key_name(binding->keys[i], scratch[i]);

    for (size_t i = 0; i < count; ++i) length += strlen(parts[i]);
    if (capacity < length + count) return FALSE;
    for (size_t i = 0; i < count; ++i) {
        if (i) *out++ = '+';
        size_t n = strlen(parts[i]);
        memcpy(out, parts[i], n);
        out += n;
    }
    *out = '\0';
    return TRUE;
}

static int ascii_upper(int c)
{
    return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

static BOOL token_is(const char *token, size_t length, const char *name)
{
    if (length != strlen(name)) return FALSE;
    for (size_t i = 0; i < length; ++i)
        if (ascii_upper(token[i]) != ascii_upper(name[i])) return FALSE;
    return TRUE;
}

static BYTE named_code(const char *token, size_t length, const KeyName *names, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (token_is(token, length, names[i].name)) return names[i].code;
    return 0;
}

static int hex_digit(int c)
{
    c = ascii_upper(c);
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static BYTE parse_key(const char *token, size_t length)
{
    if (length == 1) {
        int c = ascii_upper(token[0]);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return (BYTE)c;
    }
    BYTE named = named_code(token, length, key_names, ARRAYSIZE(key_names));
    if (named) return named;
    if (token_is(token, length, "Delete")) return VK_DELETE;
    if (token_is(token, length, "Escape")) return VK_ESCAPE;

    if (length == 5 && token_is(token, 3, "VK_")) {
        int high = hex_digit(token[3]), low = hex_digit(token[4]);
        if (high >= 0 && low >= 0) return (BYTE)(high * 16 + low);
    }
    if (length == 7 && token_is(token, 6, "Numpad") && token[6] >= '0' && token[6] <= '9')
        return (BYTE)(VK_NUMPAD0 + token[6] - '0');
    if ((length == 2 || length == 3) && ascii_upper(token[0]) == 'F' &&
        token[1] >= '1' && token[1] <= '9') {
        int number = token[1] - '0';
        if (length == 3) {
            if (token[2] < '0' || token[2] > '9') return 0;
            number = number * 10 + token[2] - '0';
        }
        if (number <= 24) return (BYTE)(VK_F1 + number - 1);
    }
    return 0;
}

BOOL asb_keybind_parse(const char *text, AsbKeybind *out)
{
    AsbKeybind binding = {0};
    if (!text || !out) return FALSE;
    for (;;) {
        const char *plus = strchr(text, '+');
        const char *end = plus ? plus : text + strlen(text);
        while (text < end && (*text == ' ' || *text == '\t')) ++text;
        while (end > text && (end[-1] == ' ' || end[-1] == '\t')) --end;
        size_t length = (size_t)(end - text);
        if (!length) return FALSE;

        BYTE modifier = named_code(text, length, modifier_names, ARRAYSIZE(modifier_names));
        if (modifier) {
            if (binding.count || (binding.mods & modifier)) return FALSE;
            binding.mods |= modifier;
        } else {
            BYTE key = parse_key(text, length);
            if (!key || binding.count == ARRAYSIZE(binding.keys)) return FALSE;
            binding.keys[binding.count++] = key;
        }
        if (!plus) break;
        text = plus + 1;
    }
    if (!asb_keybind_valid(&binding)) return FALSE;
    *out = binding;
    return TRUE;
}

AsbKeybindResult asb_keybind_feed(AsbKeybindMatcher *matcher,
    const AsbKeybind *binding, UINT vk, BOOL up, BYTE mods)
{
    enum { KEY_UP, KEY_DOWN, KEY_SWALLOWED };
    if (!matcher) return ASB_KEYBIND_PASS;
    matcher->replay_vk = 0;

    BYTE previous = KEY_UP;
    if (vk < ARRAYSIZE(matcher->key_state)) {
        previous = matcher->key_state[vk];
        if (previous == KEY_SWALLOWED) {
            if (up) matcher->key_state[vk] = KEY_UP;
            return ASB_KEYBIND_HOLD;
        }
        matcher->key_state[vk] = up ? KEY_UP : KEY_DOWN;
    }

    BOOL eligible = asb_keybind_valid(binding) && mods == binding->mods;
    if (matcher->pending.count) {
        AsbKeybind pending = matcher->pending;
        if (eligible && binding->count == 2 && pending.mods == binding->mods &&
            pending.keys[0] == binding->keys[0] && pending.keys[1] == binding->keys[1] && !up) {
            if (vk == pending.keys[0]) return ASB_KEYBIND_HOLD;
            if (vk == pending.keys[1] && previous == KEY_UP) {
                matcher->pending.count = 0;
                matcher->key_state[pending.keys[0]] = KEY_SWALLOWED;
                matcher->key_state[vk] = KEY_SWALLOWED;
                return ASB_KEYBIND_MATCH;
            }
        }
        matcher->pending.count = 0;
        matcher->replay_vk = pending.keys[0];
        return ASB_KEYBIND_REPLAY;
    }

    if (!eligible || up || previous != KEY_UP || vk != binding->keys[0])
        return ASB_KEYBIND_PASS;
    if (binding->count == 1) {
        matcher->key_state[vk] = KEY_SWALLOWED;
        return ASB_KEYBIND_MATCH;
    }

    /* With the default, Ctrl+; reaches the guest late, on release or on the
     * next unrelated event. This lets Ctrl+;+P consume both key presses. */
    matcher->pending = *binding;
    return ASB_KEYBIND_HOLD;
}
