// SPDX-License-Identifier: AGPL-3.0-or-later
// Embeds as inline cards (app/src/discord/embeds.hpp) and their bridge into the message model
// (client.cpp message_from / apply_message_update): parsing (rich, image, gifv with and without
// video, article without a picture), the synthesised attachment on the existing image path,
// dedupe, the per-message cap, and a message without embeds unchanged.
#include "../app/src/discord/client.cpp"

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <iostream>

namespace hui::sys
{
int logged = 0;
std::string last_log;
void log(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ++logged;
    last_log = buf;
}
} // namespace hui::sys

namespace discord
{
const User *find_user(const Snapshot &snapshot, const std::string &id)
{
    return snapshot.me.id == id ? &snapshot.me : nullptr;
}
std::size_t emoji_length(std::string_view, std::size_t) { return 0; }
bool render_lottie(const std::string &, int, FrameSheet &, int) { return false; }
bool decode_gif(const std::string &, FrameSheet &) { return false; }
} // namespace discord

extern "C"
{
stbi_uc *stbi_load_from_memory(stbi_uc const *, int, int *, int *, int *, int) { return nullptr; }
void stbi_image_free(void *) {}
}

using nlohmann::json;
namespace em = discord::embeds;

static bool has(const std::string &s, const std::string &part) { return s.find(part) != std::string::npos; }

static int cards(const discord::Message &m)
{
    int n = 0;
    for (const discord::Attachment &a : m.attachments)
        n += a.embed ? 1 : 0;
    return n;
}

static const char *kInstagram = R"({
    "id": "500", "channel_id": "c", "type": 0,
    "content": "https://www.instagram.com/p/C0abc/",
    "author": {"id": "2", "username": "feed"},
    "embeds": [{
        "type": "rich", "url": "https://www.instagram.com/p/C0abc/",
        "title": "Night Shift on Instagram", "description": "caption\nsecond line",
        "provider": {"name": "Instagram"}, "color": 13500529,
        "thumbnail": {
            "url": "https://scontent-lhr8-1.cdninstagram.com/v/t51.29350-15/1_n.jpg?stp=dst-jpg&_nc_ht=x&oh=00_A&oe=67AB",
            "proxy_url": "https://images-ext-1.discordapp.net/external/AbCdEf/%3Fstp%3Ddst-jpg/https/scontent-lhr8-1.cdninstagram.com/v/t51.29350-15/1_n.jpg",
            "width": 1080, "height": 1350, "flags": 0}
    }]
})";

static void test_rich_instagram()
{
    const json m = json::parse(kInstagram);
    const em::Result r = em::cards_for(m);
    assert(r.cards.size() == 1 && r.skipped.empty() && !r.hide_content);
    const discord::Attachment &a = r.cards[0];
    assert(a.image && a.embed && !a.voice);
    assert(a.embed_site == "Instagram" && a.embed_title == "Night Shift on Instagram");
    assert(a.embed_link == "https://www.instagram.com/p/C0abc/");
    // The images-ext proxy copy, never the raw Instagram host.
    assert(a.url.rfind("https://images-ext-1.discordapp.net/external/", 0) == 0 && has(a.url, "format=png&width=440&height=248"));
    assert(em::host_of(a.url) == "images-ext-1.discordapp.net" && em::host_of(a.full_url) == "images-ext-1.discordapp.net");
    assert(em::fetchable(a.url) && !em::fetchable("https://scontent-lhr8-1.cdninstagram.com/v/1_n.jpg"));
    // 1080x1350 fitted in 1760x860: 688x860.
    assert(has(a.full_url, "format=jpeg&width=688&height=860"));

    // Through message_from: the link text stays, the card follows the (no) posted attachments.
    const discord::Message msg = discord::message_from(m, "1");
    assert(msg.content == "https://www.instagram.com/p/C0abc/");
    assert(msg.attachments.size() == 1 && cards(msg) == 1);
    assert(discord::inline_image::image_count(msg) == 1); // the full-screen viewer pages to it
    const discord::inline_image::Size drawn =
        discord::inline_image::fit(discord::inline_image::source_size(msg.attachments[0]), 600.0f);
    assert(drawn.known && drawn.h <= discord::inline_image::kMaxH && drawn.w <= 600.0f);
    const std::string inline_url = discord::inline_image::url_for(msg.attachments[0], drawn);
    assert(inline_url.rfind("https://images-ext-1.discordapp.net/", 0) == 0 && has(inline_url, "format=jpeg&width=320&height=400"));
    assert(em::encoded_size(inline_url) < em::kMaxEncodedUrl);
}

static void test_instagram_untitled()
{
    // No provider or title: the site from the page's host, the title from the author.
    const json m = json::parse(R"J({"id":"501","content":"","embeds":[{"type":"rich",
        "url":"https://www.instagram.com/reel/xyz/","author":{"name":"nightshift (@night.shift)"},
        "image":{"url":"https://scontent.cdninstagram.com/a.jpg",
                 "proxy_url":"https://images-ext-2.discordapp.net/external/q/https/scontent.cdninstagram.com/a.jpg",
                 "width":640,"height":640}}]})J");
    const em::Result r = em::cards_for(m);
    assert(r.cards.size() == 1);
    assert(r.cards[0].embed_site == "instagram.com" && r.cards[0].embed_title == "nightshift (@night.shift)");
    const discord::Message msg = discord::message_from(m, "1");
    assert(msg.content.empty() && cards(msg) == 1); // no "[Embed: ...]" text: the card says it
}

static void test_image_and_gifv()
{
    // A bare link to a picture: the picture alone (the link would show the same thing twice).
    const json image = json::parse(R"({"id":"502","type":0,"content":"https://i.example.com/cat.png",
        "embeds":[{"type":"image","url":"https://i.example.com/cat.png",
                   "thumbnail":{"url":"https://i.example.com/cat.png",
                                "proxy_url":"https://images-ext-1.discordapp.net/external/z/https/i.example.com/cat.png",
                                "width":800,"height":600}}]})");
    em::Result r = em::cards_for(image);
    assert(r.cards.size() == 1 && r.hide_content);
    discord::Message msg = discord::message_from(image, "1");
    assert(msg.content.empty() && cards(msg) == 1);
    assert(msg.attachments[0].embed_site == "i.example.com");

    // gifv without a video (thumbnail only): a still card, the link hidden.
    const json gifv = json::parse(R"({"id":"503","type":0,"content":"https://tenor.com/view/dance-gif-123",
        "embeds":[{"type":"gifv","url":"https://tenor.com/view/dance-gif-123","provider":{"name":"Tenor"},
                   "thumbnail":{"url":"https://media.tenor.com/abc/AAAAe/dance.png",
                                "proxy_url":"https://images-ext-1.discordapp.net/external/t/https/media.tenor.com/abc/AAAAe/dance.png",
                                "width":498,"height":280}}]})");
    r = em::cards_for(gifv);
    assert(r.cards.size() == 1 && r.hide_content && r.cards[0].embed_site == "Tenor");
    assert(has(r.cards[0].full_url, "width=498&height=280")); // small: its own size
    msg = discord::message_from(gifv, "1");
    assert(msg.content.empty() && cards(msg) == 1);

    // gifv with a video: the same still (no video decode here).
    json with_video = gifv;
    with_video["embeds"][0]["video"] = {{"url", "https://media.tenor.com/abc/AAAPo/dance.mp4"},
                                        {"proxy_url", "https://images-ext-1.discordapp.net/external/v/dance.mp4"},
                                        {"width", 498}, {"height", 280}};
    r = em::cards_for(with_video);
    assert(r.cards.size() == 1 && has(r.cards[0].url, "dance.png") && !has(r.cards[0].url, ".mp4"));

    // A gifv with text around the link: the text stays.
    json chatty = gifv;
    chatty["content"] = "look at this https://tenor.com/view/dance-gif-123";
    msg = discord::message_from(chatty, "1");
    assert(msg.content == "look at this https://tenor.com/view/dance-gif-123" && cards(msg) == 1);
}

static void test_no_picture()
{
    // An article without a picture: no card, said why; an empty message still names it.
    const json m = json::parse(R"({"id":"504","content":"","embeds":[{"type":"article","title":"Patch notes",
        "url":"https://example.com/notes","description":"..."}]})");
    const em::Result r = em::cards_for(m);
    assert(r.cards.empty() && r.skipped.size() == 1 && has(r.skipped[0], "embed 0 (article): no image or thumbnail"));
    hui::sys::logged = 0;
    const discord::Message msg = discord::message_from(m, "1");
    assert(msg.content == "[Embed: Patch notes]" && msg.attachments.empty());
    assert(hui::sys::logged == 1 && has(hui::sys::last_log, "message 504: embeds not drawn: embed 0 (article)"));

    // A picture only on its own host (no Discord proxy copy): not fetched, said why.
    const json raw = json::parse(R"({"id":"505","content":"x","embeds":[{"type":"rich",
        "thumbnail":{"url":"https://scontent.cdninstagram.com/a.jpg","width":10,"height":10}}]})");
    const em::Result rr = em::cards_for(raw);
    assert(rr.cards.empty() && has(rr.skipped[0], "thumbnail on scontent.cdninstagram.com without a Discord proxy copy"));
    // A picture whose own url is on the media proxy is used as is.
    const json direct = json::parse(R"({"id":"506","content":"x","embeds":[{"type":"image",
        "image":{"url":"https://media.discordapp.net/attachments/1/2/p.png","width":10,"height":10}}]})");
    assert(em::cards_for(direct).cards.size() == 1);
    // Nonsense: not an object, a picture without a URL, a proxy on another host.
    const json junk = json::parse(R"({"id":"507","content":"x","embeds":[3, {"type":"rich","image":{}},
        {"type":"rich","image":{"proxy_url":"https://evil.example.net/x.png"}}]})");
    const em::Result j = em::cards_for(junk);
    assert(j.cards.empty() && j.skipped.size() == 3 && has(j.skipped[0], "not an object"));
}

static void test_dedupe()
{
    // A gallery (four pictures of one post share its url): one card.
    json gallery = json::parse(R"({"id":"510","content":"https://x.com/a/status/1","embeds":[]})");
    for (int i = 0; i < 4; ++i)
        gallery["embeds"].push_back({{"type", "rich"}, {"url", "https://x.com/a/status/1"},
                                     {"image", {{"url", "https://pbs.example/" + std::to_string(i) + ".jpg"},
                                                {"proxy_url", "https://images-ext-1.discordapp.net/external/g" +
                                                                  std::to_string(i) + "/pic.jpg"}}}});
    em::Result r = em::cards_for(gallery);
    assert(r.cards.size() == 1 && r.skipped.size() == 3 && has(r.skipped[0], "another picture of the same post"));

    // The same picture twice (two embeds), and an embed of a picture already posted: once.
    const json twice = json::parse(R"({"id":"511","content":"see",
        "attachments":[{"filename":"p.png","content_type":"image/png","width":100,"height":100,
                        "url":"https://cdn.discordapp.com/attachments/1/2/p.png",
                        "proxy_url":"https://media.discordapp.net/attachments/1/2/p.png"}],
        "embeds":[{"type":"image","url":"https://a.example/1","image":{"proxy_url":"https://media.discordapp.net/attachments/1/2/p.png?ex=1"}},
                  {"type":"image","url":"https://b.example/2","image":{"proxy_url":"https://images-ext-1.discordapp.net/external/s/same.png"}},
                  {"type":"image","url":"https://c.example/3","image":{"proxy_url":"https://images-ext-1.discordapp.net/external/s/same.png?w=1"}}]})");
    r = em::cards_for(twice);
    assert(r.cards.size() == 1 && r.skipped.size() == 2);
    assert(has(r.skipped[0], "embed 0 (image): the same picture is shown already"));
    assert(has(r.skipped[1], "embed 2 (image): the same picture is shown already"));
    const discord::Message msg = discord::message_from(twice, "1");
    assert(msg.attachments.size() == 2 && !msg.attachments[0].embed && msg.attachments[1].embed);

    // A reply: the quoted message's embeds are not drawn here (nor a forward's).
    const json reply = json::parse(R"({"id":"512","type":19,"content":"agreed","embeds":[],
        "referenced_message":{"id":"400","content":"https://tenor.com/view/x","author":{"id":"3","username":"z"},
            "embeds":[{"type":"gifv","url":"https://tenor.com/view/x",
                       "thumbnail":{"proxy_url":"https://images-ext-1.discordapp.net/external/r/x.png"}}]},
        "message_snapshots":[{"message":{"content":"","embeds":[{"type":"image",
            "image":{"proxy_url":"https://images-ext-1.discordapp.net/external/f/y.png"}}]}}]})");
    const discord::Message rm = discord::message_from(reply, "1");
    assert(rm.content == "agreed" && rm.attachments.empty() && has(rm.reply_text, "tenor.com"));
    assert(em::cards_for(reply).cards.empty() && em::cards_for(reply).skipped.empty());
}

static void test_cap_and_limits()
{
    json many = json::parse(R"({"id":"520","content":"links","embeds":[]})");
    for (int i = 0; i < 5; ++i)
        many["embeds"].push_back({{"type", "article"}, {"url", "https://site" + std::to_string(i) + ".example/"},
                                  {"title", "Page " + std::to_string(i)},
                                  {"thumbnail", {{"proxy_url", "https://images-ext-1.discordapp.net/external/m" +
                                                                   std::to_string(i) + "/t.jpg"},
                                                 {"width", 400}, {"height", 300}}}});
    const em::Result r = em::cards_for(many);
    assert(r.cards.size() == em::kMaxCards && em::kMaxCards == 2);
    assert(r.cards[0].embed_title == "Page 0" && r.cards[1].embed_title == "Page 1");
    assert(r.skipped.size() == 3 && has(r.skipped[0], "embed 2 (article): over the 2-a-message cap"));
    hui::sys::logged = 0;
    const discord::Message msg = discord::message_from(many, "1");
    assert(cards(msg) == 2 && hui::sys::logged == 1 && has(hui::sys::last_log, "embed 4 (article): over the 2-a-message cap"));

    // A proxy URL too long for the core's 2048-byte request: skipped, said why.
    const std::string long_url = "https://images-ext-1.discordapp.net/external/h/" + std::string(1400, '/');
    json tall = json::parse(R"({"id":"521","content":"x","embeds":[{"type":"image"}]})");
    tall["embeds"][0]["image"] = {{"proxy_url", long_url}};
    const em::Result t = em::cards_for(tall);
    assert(t.cards.empty() && has(t.skipped[0], "too long for the core's image fetch"));

    // Absurd sizes fall back to the width-only copy; the drawn size stays within the list's caps.
    json huge = json::parse(R"({"id":"522","content":"x","embeds":[{"type":"image",
        "image":{"proxy_url":"https://images-ext-1.discordapp.net/external/b/big.png","width":1e300,"height":-5}}]})");
    const em::Result hg = em::cards_for(huge);
    assert(hg.cards.size() == 1 && has(hg.cards[0].full_url, "format=jpeg&width=1760") && !has(hg.cards[0].full_url, "height="));
    const discord::inline_image::Size d = discord::inline_image::fit(discord::inline_image::source_size(hg.cards[0]));
    assert(d.w <= discord::inline_image::kMaxW && d.h <= discord::inline_image::kMaxH);

    // Titles: one line, bounded, cut on a character boundary.
    std::string title;
    for (int i = 0; i < 80; ++i)
        title += "\xC3\xA9"; // é, 2 bytes each
    const std::string cut = em::one_line(title + "\nsecond", 120);
    assert(cut.size() == 120 + 3 && cut.compare(120, 3, "\xE2\x80\xA6") == 0);
    assert(em::one_line("  a\tb \r\n c") == "a b");
}

static void test_no_embeds_unchanged()
{
    // A message without embeds (absent or empty) reads exactly as before: same text, the posted
    // picture's URLs as the attachment path always built them, nothing logged.
    const char *base = R"({"id":"530","channel_id":"c","type":0,"content":"hello there",
        "author":{"id":"2","username":"bob"},
        "attachments":[{"filename":"shot.png","content_type":"image/png","size":2048,"width":3000,"height":2000,
                        "url":"https://cdn.discordapp.com/attachments/1/2/shot.png",
                        "proxy_url":"https://media.discordapp.net/attachments/1/2/shot.png"}]})";
    json absent = json::parse(base), empty = json::parse(base);
    empty["embeds"] = json::array();
    hui::sys::logged = 0;
    for (const json &m : {absent, empty})
    {
        const discord::Message msg = discord::message_from(m, "1");
        assert(msg.content == "hello there" && msg.attachments.size() == 1 && cards(msg) == 0);
        const discord::Attachment &a = msg.attachments[0];
        assert(a.image && !a.embed && a.embed_site.empty() && a.embed_title.empty());
        assert(a.url == "https://media.discordapp.net/attachments/1/2/shot.png?format=png&width=440&height=248");
        // As the attachment code built it before set_proxy_urls was shared (truncated, not rounded).
        const double scale = std::min({1.0, 1760.0 / 3000.0, 860.0 / 2000.0});
        assert(a.full_url == "https://media.discordapp.net/attachments/1/2/shot.png?format=jpeg&width=" +
                                 std::to_string(discord::clamp_num(3000.0 * scale, 0)) +
                                 "&height=" + std::to_string(discord::clamp_num(2000.0 * scale, 0)));
    }
    assert(hui::sys::logged == 0);
    const json plain = json::parse(R"({"id":"531","content":"just text"})");
    const discord::Message p = discord::message_from(plain, "1");
    assert(p.content == "just text" && p.attachments.empty());
    const json nothing = json::parse(R"({"id":"532","content":"","type":0})");
    assert(discord::message_from(nothing, "1").content == "[A message this app cannot show yet]");
}

static void test_update()
{
    // Sent with a link; Discord adds the preview a moment later (no edited_timestamp).
    const json sent = json::parse(R"({"id":"540","type":0,"content":"https://www.instagram.com/p/C0abc/","embeds":[]})");
    discord::Message m = discord::message_from(sent, "1");
    assert(cards(m) == 0);
    json unfurl = json::parse(kInstagram);
    unfurl["id"] = "540";
    unfurl["edited_timestamp"] = nullptr;
    discord::apply_message_update(m, unfurl);
    assert(cards(m) == 1 && !m.edited && m.content == "https://www.instagram.com/p/C0abc/");
    // Again (Discord can send it twice): still one card.
    discord::apply_message_update(m, unfurl);
    assert(cards(m) == 1);
    // A partial update (no embeds key, content null): text and card kept.
    const json partial = json::parse(R"({"id":"540","content":null,"edited_timestamp":null})");
    discord::apply_message_update(m, partial);
    assert(cards(m) == 1 && m.content == "https://www.instagram.com/p/C0abc/" && !m.edited);
    // A real edit: the text changes and it says so; the embeds gone, so is the card.
    const json edit = json::parse(R"({"id":"540","content":"never mind","edited_timestamp":"2026-12-05T10:00:00+00:00","embeds":[]})");
    discord::apply_message_update(m, edit);
    assert(cards(m) == 0 && m.content == "never mind" && m.edited);
    // A GIF link unfurled later: the link text goes, the picture comes.
    discord::Message g = discord::message_from(json::parse(R"({"id":"541","type":0,"content":"https://tenor.com/view/d-1","embeds":[]})"), "1");
    assert(g.content == "https://tenor.com/view/d-1");
    discord::apply_message_update(g, json::parse(R"({"id":"541","type":0,"content":"https://tenor.com/view/d-1","embeds":[
        {"type":"gifv","url":"https://tenor.com/view/d-1","thumbnail":{"proxy_url":"https://images-ext-1.discordapp.net/external/d/d.png"}}]})"));
    assert(g.content.empty() && cards(g) == 1);
}

int main()
{
    test_rich_instagram();
    test_instagram_untitled();
    test_image_and_gifv();
    test_no_picture();
    test_dedupe();
    test_cap_and_limits();
    test_no_embeds_unchanged();
    test_update();
    std::cout << "chat embeds: rich/Instagram, image, gifv (with and without video), no-picture, the attachment bridge,"
                 " dedupe, the 2-a-message cap, updates and the no-embeds case passed\n";
}
