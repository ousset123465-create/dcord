// SPDX-License-Identifier: AGPL-3.0-or-later
// What Discord is told (src/presence.h): the text for each console state, and op 3's "d"
// exactly as sent. The name a title id maps to comes from playing_title_name (tests/gateway.c).
// Standalone: cc -std=gnu11 -Isrc -I<cJSON dir> tests/presence.c <cJSON dir>/cJSON.c -lm
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/presence.h"

static void text_is(int share, int sony, const char *title, const char *name, int own, const char *want)
{
    char out[128];
    presence_text(share, sony, title, name, own, out, sizeof out);
    printf("  share=%d sony=%d title=%-10s name=%-12s own=%d -> \"%s\"\n", share, sony, title[0] ? title : "-",
           name[0] ? name : "-", own, out);
    assert(strcmp(out, want) == 0);
}

static void update_is(const char *text, long long start, const char *app, const char *cover, const char *want)
{
    char *s = cJSON_PrintUnformatted(presence_update(text, start, app, cover)); // leaked: a test
    printf("  %s\n", s);
    assert(strcmp(s, want) == 0);
    free(s);
}

int main(void)
{
    puts("presence_text:");
    text_is(1, 0, "PPSA01325", "Astro Bot", 0, "Astro Bot");
    text_is(1, 0, "PPSA01325", "Astro Bot", 1, "Astro Bot"); // a game wins
    text_is(1, 0, "PPSA09999", "", 0, PRESENCE_UNNAMED);     // no name: never the title id
    text_is(1, 0, "", "", 1, PRESENCE_PS5);                  // this app in front
    text_is(1, 0, "", "", 0, "");                            // nothing in front: clear
    text_is(0, 0, "PPSA01325", "Astro Bot", 0, "");          // share_game off
    text_is(0, 0, "", "", 1, "");
    text_is(1, 1, "PPSA01325", "Astro Bot", 0, "");          // Sony posts the game
    text_is(1, 1, "", "", 1, PRESENCE_PS5);                  // ... but not "PS5"
    char small[4];
    presence_text(1, 0, "", "", 1, small, sizeof small);
    assert(strcmp(small, "PS5") == 0);

    puts("presence_update:");
    update_is("Astro Bot", 1764500000000LL, "1565829739241807882", "mp:external/ab/x.png",
              "{\"status\":\"unknown\",\"since\":0,\"activities\":[{\"type\":0,\"name\":\"Astro Bot\","
              "\"timestamps\":{\"start\":1764500000000},\"application_id\":\"1565829739241807882\","
              "\"assets\":{\"large_image\":\"mp:external/ab/x.png\",\"large_text\":\"Astro Bot\"}}],\"afk\":false}");
    update_is("PS5", 1764500000000LL, "1565829739241807882", "",
              "{\"status\":\"unknown\",\"since\":0,\"activities\":[{\"type\":0,\"name\":\"PS5\","
              "\"timestamps\":{\"start\":1764500000000},\"application_id\":\"1565829739241807882\"}],\"afk\":false}");
    update_is("a PS5 game", 1764500000000LL, "", "",
              "{\"status\":\"unknown\",\"since\":0,\"activities\":[{\"type\":0,\"name\":\"a PS5 game\","
              "\"timestamps\":{\"start\":1764500000000}}],\"afk\":false}");
    update_is("", 0, "1565829739241807882", "mp:x", "{\"status\":\"unknown\",\"since\":0,\"activities\":[],\"afk\":false}");
    update_is(NULL, 0, NULL, NULL, "{\"status\":\"unknown\",\"since\":0,\"activities\":[],\"afk\":false}");

    // Privacy: nothing but the activity fields above leaves the console.
    cJSON *d = presence_update("Astro Bot", 1, "1", "mp:x");
    cJSON *a = cJSON_GetArrayItem(cJSON_GetObjectItem(d, "activities"), 0), *f;
    cJSON_ArrayForEach(f, a)
        assert(strcmp(f->string, "type") == 0 || strcmp(f->string, "name") == 0 || strcmp(f->string, "timestamps") == 0 ||
               strcmp(f->string, "application_id") == 0 || strcmp(f->string, "assets") == 0);
    cJSON_Delete(d);
    puts("presence: ok");
    return 0;
}
