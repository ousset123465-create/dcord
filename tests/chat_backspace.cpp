// SPDX-License-Identifier: AGPL-3.0-or-later
// Backspace in the chat message field (app/src/screens/keyboard.cpp): one press takes away one
// whole user-perceived character (a grapheme cluster) - a multi-byte letter, a 4-byte emoji, an
// emoji with its variation selector, a skin tone, a ZWJ family or profession, a flag, a keycap,
// a tag flag, a letter with a combining accent - and what remains is always valid UTF-8. Both
// ways of erasing are driven: a hardware keyboard's '\b' and Square on the controller. The
// character counter (full(), Discord's 2000) counts code points as the server does, and a long run of flags or emoji
// erases one at a time.
#include "../app/src/screens/keyboard.cpp"

#include <cstdio>
#include <string>

namespace
{

int failures = 0;

bool valid_utf8(const std::string &s)
{
    for (std::size_t i = 0; i < s.size();)
    {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (n == 0 || i + n > s.size())
            return false;
        std::uint32_t cp = n == 1 ? c : c & (0x7F >> n);
        for (std::size_t k = 1; k < n; ++k)
        {
            const unsigned char d = static_cast<unsigned char>(s[i + k]);
            if ((d & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        const std::uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < least[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += n;
    }
    return true;
}

std::string hex(const std::string &s)
{
    std::string out;
    char b[4];
    for (const unsigned char c : s)
    {
        std::snprintf(b, sizeof b, "%02X", c);
        out += out.empty() ? "" : " ";
        out += b;
    }
    return out.empty() ? "(empty)" : out;
}

struct Rig
{
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::Keyboard keys{ink};
    hui::ui::Feedback feedback;

    void backspace_typed() // a hardware keyboard's Backspace
    {
        hui::InputFrame in;
        in.typed = "\b";
        keys.update(in, 0.016f, feedback);
    }
    void backspace_square() // Square on the controller (the Erase key goes through the same erase())
    {
        hui::InputFrame in;
        in.pressed = in.held = hui::action_bit(hui::Action::west);
        keys.update(in, 0.016f, feedback);
        hui::InputFrame up; // let go, so the next press is a press
        keys.update(up, 0.016f, feedback);
    }
};

void check(const char *name, const std::string &before, const std::string &after)
{
    for (int way = 0; way < 2; ++way)
    {
        Rig rig;
        rig.keys.set_text(before);
        way == 0 ? rig.backspace_typed() : rig.backspace_square();
        const std::string &got = rig.keys.text();
        const bool ok = got == after && valid_utf8(got);
        std::printf("%s %-34s %-6s -> [%s]%s\n", ok ? "PASS" : "FAIL", name, way == 0 ? "bksp" : "square",
                    hex(got.substr(2)).c_str(), valid_utf8(got) ? "" : " INVALID UTF-8");
        if (!ok)
        {
            std::printf("     wanted [%s]\n", hex(after.substr(2)).c_str());
            ++failures;
        }
    }
}

} // namespace

int main()
{
    const std::string p = "hi"; // every case sits after a plain prefix, which must survive
    // A plain multi-byte letter: two bytes, three bytes.
    check("2-byte letter e-acute", p + "\xC3\xA9", p);
    check("3-byte letter (CJK)", p + "\xE4\xB8\xAD", p);
    check("letter + combining acute", p + "e\xCC\x81", p);
    check("two letters, last goes", p + "\xC3\xA9\xC3\xA9", p + "\xC3\xA9");
    // A 4-byte emoji.
    check("4-byte emoji grinning", p + "\xF0\x9F\x98\x80", p);
    check("emoji after emoji", p + "\xF0\x9F\x98\x80\xF0\x9F\x94\xA5", p + "\xF0\x9F\x98\x80");
    // Variation selector FE0F.
    check("heart + FE0F", p + "\xE2\x9D\xA4\xEF\xB8\x8F", p);
    check("sun + FE0F", p + "\xE2\x98\x80\xEF\xB8\x8F", p);
    check("check mark + FE0E (text style)", p + "\xE2\x9C\x94\xEF\xB8\x8E", p);
    // Skin tones 1F3FB..1F3FF.
    check("thumbs up + tone 3", p + "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD", p);
    check("victory (BMP) + tone 5", p + "\xE2\x9C\x8C\xF0\x9F\x8F\xBF", p);
    check("waving + tone 1", p + "\xF0\x9F\x91\x8B\xF0\x9F\x8F\xBB", p);
    // ZWJ sequences: family, profession, with tones, with FE0F inside.
    check("family MWGB (ZWJ)", p + "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6", p);
    check("technologist tone 3 (ZWJ)", p + "\xF0\x9F\x91\xA9\xF0\x9F\x8F\xBD\xE2\x80\x8D\xF0\x9F\x92\xBB", p);
    check("health worker FE0F (ZWJ)", p + "\xF0\x9F\xA7\x91\xE2\x80\x8D\xE2\x9A\x95\xEF\xB8\x8F", p);
    check("rainbow flag (ZWJ)", p + "\xF0\x9F\x8F\xB3\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x8C\x88", p);
    check("kiss, two tones (ZWJ, 35 bytes)",
          p + "\xF0\x9F\x91\xA9\xF0\x9F\x8F\xBB\xE2\x80\x8D\xE2\x9D\xA4\xEF\xB8\x8F\xE2\x80\x8D\xF0\x9F\x92\x8B"
              "\xE2\x80\x8D\xF0\x9F\x91\xA8\xF0\x9F\x8F\xBF",
          p);
    check("family, four tones (ZWJ, 41 bytes)",
          p + "\xF0\x9F\x91\xA8\xF0\x9F\x8F\xBB\xE2\x80\x8D\xF0\x9F\x91\xA9\xF0\x9F\x8F\xBC\xE2\x80\x8D"
              "\xF0\x9F\x91\xA7\xF0\x9F\x8F\xBD\xE2\x80\x8D\xF0\x9F\x91\xA6\xF0\x9F\x8F\xBE",
          p);
    // Flags: two regional indicators; a run of flags loses only the last.
    check("flag FR", p + "\xF0\x9F\x87\xAB\xF0\x9F\x87\xB7", p);
    check("flags US FR -> US", p + "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8\xF0\x9F\x87\xAB\xF0\x9F\x87\xB7",
          p + "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8");
    check("flags x6 -> x5",
          p + "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8\xF0\x9F\x87\xAB\xF0\x9F\x87\xB7\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA"
              "\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5\xF0\x9F\x87\xAE\xF0\x9F\x87\xB9\xF0\x9F\x87\xAC\xF0\x9F\x87\xA7",
          p + "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8\xF0\x9F\x87\xAB\xF0\x9F\x87\xB7\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA"
              "\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5\xF0\x9F\x87\xAE\xF0\x9F\x87\xB9");
    check("lone regional indicator", p + "\xF0\x9F\x87\xAB", p);
    check("tag flag Scotland", p + "\xF0\x9F\x8F\xB4\xF3\xA0\x81\xA7\xF3\xA0\x81\xA2\xF3\xA0\x81\xB3\xF3\xA0\x81\xA3\xF3\xA0\x81\xB4\xF3\xA0\x81\xBF", p);
    // Keycaps: digit FE0F 20E3, # FE0F 20E3, digit 20E3.
    check("keycap 1", p + "1\xEF\xB8\x8F\xE2\x83\xA3", p);
    check("keycap #", p + "#\xEF\xB8\x8F\xE2\x83\xA3", p);
    check("keycap 7 without FE0F", p + "7\xE2\x83\xA3", p);
    check("keycap after a digit", p + "5" + "1\xEF\xB8\x8F\xE2\x83\xA3", p + "5");
    // A run of emoji in a row, then many: each press takes one.
    {
        std::string many = p;
        for (int i = 0; i < 30; ++i)
            many += "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD";
        Rig rig;
        rig.keys.set_text(many);
        int presses = 0;
        while (rig.keys.text().size() > p.size() && presses < 100)
        {
            rig.backspace_typed();
            ++presses;
            if (!valid_utf8(rig.keys.text()))
                break;
        }
        const bool ok = presses == 30 && rig.keys.text() == p;
        std::printf("%s %-34s        -> %d presses\n", ok ? "PASS" : "FAIL", "30 toned thumbs, one press each", presses);
        failures += !ok;
    }
    // The character counter: Discord's limit is 2000 code points, as the server counts them;
    // a toned emoji is two (thumb + tone), so 1000 of them fill the field.
    {
        Rig rig;
        std::string text;
        for (int i = 0; i < 999; ++i)
            text += "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD";
        rig.keys.set_text(text);
        rig.keys.insert("\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD"); // code points 1999 and 2000 fit
        rig.keys.insert("a");                                  // the 2001st does not
        const bool ok = rig.keys.text().size() == 1000 * 8;
        std::printf("%s %-34s        -> %zu bytes (want %d)\n", ok ? "PASS" : "FAIL", "counter counts code points",
                    rig.keys.text().size(), 1000 * 8);
        failures += !ok;
    }
    // At the limit a hardware keyboard's bytes arrive one by one: a letter is taken whole or not at all.
    {
        Rig rig;
        rig.keys.set_text(std::string(1999, 'a'));
        hui::InputFrame in;
        in.typed = "\xC3\xA9\xC3\xA9"; // two e-acutes; only the first fits
        rig.keys.update(in, 0.016f, rig.feedback);
        const bool ok = rig.keys.text() == std::string(1999, 'a') + "\xC3\xA9" && valid_utf8(rig.keys.text());
        std::printf("%s %-34s        -> tail [%s]%s\n", ok ? "PASS" : "FAIL", "typed at the limit, never split",
                    hex(rig.keys.text().substr(1997)).c_str(), valid_utf8(rig.keys.text()) ? "" : " INVALID UTF-8");
        failures += !ok;
    }
    // The same with one byte a frame, as the remote 'type' request delivers them.
    {
        Rig rig;
        rig.keys.set_text(std::string(1999, 'a'));
        for (const char c : std::string("\xC3\xA9\xF0\x9F\x98\x80"))
        {
            hui::InputFrame in;
            in.typed = std::string(1, c);
            rig.keys.update(in, 0.016f, rig.feedback);
        }
        const bool ok = rig.keys.text() == std::string(1999, 'a') + "\xC3\xA9" && valid_utf8(rig.keys.text());
        std::printf("%s %-34s        -> tail [%s]%s\n", ok ? "PASS" : "FAIL", "byte a frame at the limit",
                    hex(rig.keys.text().substr(1997)).c_str(), valid_utf8(rig.keys.text()) ? "" : " INVALID UTF-8");
        failures += !ok;
    }
    std::printf("%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
