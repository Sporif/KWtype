#pragma once

#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>

namespace
{
    struct XKBStateDeleter {
        void operator()(struct xkb_state *state) const
        {
            return xkb_state_unref(state);
        }
    };
    struct XKBKeymapDeleter {
        void operator()(struct xkb_keymap *keymap) const
        {
            return xkb_keymap_unref(keymap);
        }
    };
    struct XKBContextDeleter {
        void operator()(struct xkb_context *context) const
        {
            return xkb_context_unref(context);
        }
    };
    struct XKBComposeTableDeleter {
        void operator()(struct xkb_compose_table *table) const
        {
            return xkb_compose_table_unref(table);
        }
    };
    struct XKBComposeStateDeleter {
        void operator()(struct xkb_compose_state *state) const
        {
            return xkb_compose_state_unref(state);
        }
    };
    using ScopedXKBState = std::unique_ptr<struct xkb_state, XKBStateDeleter>;
    using ScopedXKBKeymap = std::unique_ptr<struct xkb_keymap, XKBKeymapDeleter>;
    using ScopedXKBContext = std::unique_ptr<struct xkb_context, XKBContextDeleter>;
    using ScopedXKBComposeTable = std::unique_ptr<struct xkb_compose_table, XKBComposeTableDeleter>;
    using ScopedXKBComposeState = std::unique_ptr<struct xkb_compose_state, XKBComposeStateDeleter>;
}

class Xkb
{
public:
    // The offset between KEY_* numbering, and keycodes in the XKB evdev dataset.
    static constexpr uint EVDEV_OFFSET = 8;
    // Levels typed by KWtype: none, Shift, AltGr, Shift+AltGr.
    static constexpr uint TYPED_LEVELS = 4;

    struct Code {
        uint32_t level;
        uint32_t code;
        uint32_t layout;
    };

    std::optional<Code> keycodeFromKeysym(xkb_keysym_t keysym, uint32_t preferredLayout = 0)
    {
        if (!m_keymap)
            return {};

        auto num_layouts = xkb_keymap_num_layouts(m_keymap.get());
        const xkb_keycode_t max = xkb_keymap_max_keycode(m_keymap.get());

        // Search the preferred (current) layout first to minimize layout switches.
        // Characters common to multiple layouts (e.g. ASCII letters) will be found
        // on the current layout, avoiding an unnecessary switch and the race condition
        // between FakeInput (Wayland) and setLayout (DBus).
        for (uint32_t i = 0; i < num_layouts; i++) {
            uint32_t layout = (preferredLayout + i) % num_layouts;
            for (xkb_keycode_t keycode = xkb_keymap_min_keycode(m_keymap.get()); keycode < max; keycode++) {
                uint levelCount = xkb_keymap_num_levels_for_key(m_keymap.get(), keycode, layout);
                for (uint currentLevel = 0; currentLevel < levelCount; currentLevel++) {
                    const xkb_keysym_t *syms;
                    uint num_syms = xkb_keymap_key_get_syms_by_level(m_keymap.get(), keycode, layout, currentLevel, &syms);
                    for (uint sym = 0; sym < num_syms; sym++) {
                        if (syms[sym] == keysym) {
                            return Code{currentLevel, keycode - EVDEV_OFFSET, layout};
                        }
                    }
                }
            }
        }
        return {};
    }

    // Keysym the compositor produces for a key typed the way KWtype types it:
    // on the given layout, at the given level, optionally with Caps Lock on.
    // This replays the same key events on a fresh xkb_state, so key types,
    // Caps Lock behaviour and level switches all come from the real keymap.
    xkb_keysym_t simulatedKeysym(uint32_t code, uint32_t layout, uint32_t level, bool capsLock)
    {
        if (!m_keymap)
            return XKB_KEY_NoSymbol;
        ScopedXKBState state(xkb_state_new(m_keymap.get()));
        if (!state)
            return XKB_KEY_NoSymbol;
        xkb_state_update_mask(state.get(), 0, 0, 0, 0, 0, layout);
        if (capsLock) {
            xkb_state_update_key(state.get(), KEY_CAPSLOCK + EVDEV_OFFSET, XKB_KEY_DOWN);
            xkb_state_update_key(state.get(), KEY_CAPSLOCK + EVDEV_OFFSET, XKB_KEY_UP);
        }
        if (level == 1 || level == 3)
            xkb_state_update_key(state.get(), KEY_LEFTSHIFT + EVDEV_OFFSET, XKB_KEY_DOWN);
        if (level == 2 || level == 3)
            xkb_state_update_key(state.get(), KEY_RIGHTALT + EVDEV_OFFSET, XKB_KEY_DOWN);
        return xkb_state_key_get_one_sym(state.get(), code + EVDEV_OFFSET);
    }

    // A key that produces the keysym when typed with Caps Lock on, e.g. È from
    // the è key on an Italian layout. Only returned if the keymap really does so:
    // on some layouts Caps Lock selects the shifted level instead (digits on AZERTY).
    std::optional<Code> capsLockCodeFromKeysym(xkb_keysym_t keysym, uint32_t preferredLayout = 0)
    {
        if (!m_keymap)
            return {};
        auto num_layouts = xkb_keymap_num_layouts(m_keymap.get());
        const xkb_keycode_t max = xkb_keymap_max_keycode(m_keymap.get());

        for (uint32_t i = 0; i < num_layouts; i++) {
            uint32_t layout = (preferredLayout + i) % num_layouts;
            if (simulatedKeysym(KEY_CAPSLOCK, layout, 0, false) != XKB_KEY_Caps_Lock)
                continue;
            for (xkb_keycode_t keycode = xkb_keymap_min_keycode(m_keymap.get()); keycode <= max; keycode++) {
                uint32_t code = keycode - EVDEV_OFFSET;
                for (uint level = 0; level < TYPED_LEVELS; level++) {
                    if (simulatedKeysym(code, layout, level, true) == keysym)
                        return Code{level, code, layout};
                }
            }
        }
        return {};
    }

    // A dead key followed by a base key that compose into the character,
    // e.g. dead_circumflex + e for ê. Uses the user's compose table, the same
    // one clients use to handle dead keys.
    std::optional<std::pair<Code, Code>> deadKeySequenceFromChar(uint32_t ch, uint32_t preferredLayout = 0)
    {
        if (!m_keymap || !m_composeTable)
            return {};
        ScopedXKBComposeState compose(xkb_compose_state_new(m_composeTable.get(), XKB_COMPOSE_STATE_NO_FLAGS));
        if (!compose)
            return {};

        auto num_layouts = xkb_keymap_num_layouts(m_keymap.get());
        const xkb_keycode_t max = xkb_keymap_max_keycode(m_keymap.get());

        for (uint32_t i = 0; i < num_layouts; i++) {
            uint32_t layout = (preferredLayout + i) % num_layouts;
            std::vector<std::pair<Code, xkb_keysym_t>> deadKeys;
            std::vector<std::pair<Code, xkb_keysym_t>> baseKeys;
            for (xkb_keycode_t keycode = xkb_keymap_min_keycode(m_keymap.get()); keycode <= max; keycode++) {
                uint32_t code = keycode - EVDEV_OFFSET;
                for (uint level = 0; level < TYPED_LEVELS; level++) {
                    xkb_keysym_t sym = simulatedKeysym(code, layout, level, false);
                    if (sym == XKB_KEY_NoSymbol)
                        continue;
                    if (isDeadKeysym(sym))
                        deadKeys.push_back({Code{level, code, layout}, sym});
                    else
                        baseKeys.push_back({Code{level, code, layout}, sym});
                }
            }
            for (const auto &[deadCode, deadSym] : deadKeys) {
                for (const auto &[baseCode, baseSym] : baseKeys) {
                    xkb_compose_state_reset(compose.get());
                    xkb_compose_state_feed(compose.get(), deadSym);
                    xkb_compose_state_feed(compose.get(), baseSym);
                    if (xkb_compose_state_get_status(compose.get()) == XKB_COMPOSE_COMPOSED
                        && xkb_keysym_to_utf32(xkb_compose_state_get_one_sym(compose.get())) == ch)
                        return std::make_pair(deadCode, baseCode);
                }
            }
        }
        return {};
    }

    void keyboardKeymap(int32_t fd, uint32_t size)
    {
        char *map_str = static_cast<char *>(mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
        if (map_str == MAP_FAILED) {
            close(fd);
            return;
        }

        m_keymap.reset(xkb_keymap_new_from_string(m_ctx.get(), map_str, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS));
        munmap(map_str, size);
        close(fd);

        if (m_keymap)
            m_state.reset(xkb_state_new(m_keymap.get()));
        else
            m_state.reset(nullptr);
    }

    static Xkb *self()
    {
        static Xkb self;
        return &self;
    }

private:
    Xkb()
    {
        m_ctx.reset(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
        if (!m_ctx) {
            std::cout << "Failed to create xkb context";
            return;
        }
        m_keymap.reset(xkb_keymap_new_from_names(m_ctx.get(), nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS));
        if (!m_keymap) {
            std::cout << "Failed to create the keymap";
            return;
        }
        m_state.reset(xkb_state_new(m_keymap.get()));
        if (!m_state) {
            std::cout << "Failed to create the xkb state";
            return;
        }
        m_composeTable.reset(xkb_compose_table_new_from_locale(m_ctx.get(), composeLocale(), XKB_COMPOSE_COMPILE_NO_FLAGS));
    }

    static const char *composeLocale()
    {
        for (const char *var : {"LC_ALL", "LC_CTYPE", "LANG"}) {
            const char *value = std::getenv(var);
            if (value && *value)
                return value;
        }
        return "C";
    }

    static bool isDeadKeysym(xkb_keysym_t sym)
    {
        return sym >= XKB_KEY_dead_grave && sym <= XKB_KEY_dead_longsolidusoverlay;
    }

    ScopedXKBContext m_ctx;
    ScopedXKBKeymap m_keymap;
    ScopedXKBState m_state;
    ScopedXKBComposeTable m_composeTable;
};
