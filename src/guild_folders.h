// SPDX-License-Identifier: AGPL-3.0-or-later
// The account's server order and folders, as the official clients show them.
//
// The core identifies with the USER_SETTINGS_PROTO capability (gateway.c CAPABILITIES, bit 9), so
// READY carries the settings as "user_settings_proto": base64 of the protobuf
// discord_protos.discord_users.v1.PreloadedUserSettings, not the old JSON user_settings. Its
// field 14 is GuildFolders:
//   message GuildFolders { repeated GuildFolder folders = 1; repeated fixed64 guild_positions = 2; }
//   message GuildFolder  { repeated fixed64 guild_ids = 1; Int64Value id = 2;
//                          StringValue name = 3; UInt64Value color = 4; }
// (github.com/dolfies/discord-protos, PreloadedUserSettings.proto). A folder without an id is a
// lone server in the list, not a folder. USER_SETTINGS_PROTO_UPDATE {settings: {type 1, proto},
// partial} brings changes. Discord's guild objects have no "position" of their own: this is the
// only place the server order lives.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <cJSON.h>

#define GF_MAX_FOLDERS 128
#define GF_MAX_GUILDS 512
#define GF_ID 24

typedef struct {
    int has_id;       // 0: a lone server (no folder around it)
    int64_t id;
    int has_name;
    char name[104];   // Discord caps folder names at 100 bytes
    int has_color;
    uint32_t color;   // 0xRRGGBB
    int first, count; // its servers: guilds[first .. first + count)
} gf_folder;

typedef struct {
    gf_folder folders[GF_MAX_FOLDERS];
    int nfolders;
    char guilds[GF_MAX_GUILDS][GF_ID]; // every folder's servers, in order
    int nguilds;
    char positions[GF_MAX_GUILDS][GF_ID]; // legacy guild_positions (older accounts), in order
    int npositions;
} gf_settings;

// Standard base64 (padding optional) into out. The length, or -1 on a bad character or no room.
long gf_base64(const char *in, uint8_t *out, size_t cap);
// Reads guild_folders out of a PreloadedUserSettings message. 1 when the field is there (out
// filled), 0 when the message has none (a partial update about something else), -1 malformed.
int gf_parse(const uint8_t *proto, size_t n, gf_settings *out);
// Both steps on the base64 text. out is large: callers allocate it.
int gf_parse_base64(const char *b64, gf_settings *out);
// {"folders": [{"id": "123"|null, "name": "..."|null, "color": 16711680|null, "guilds": ["..."]}],
//  "positions": ["..."]}; caller deletes.
cJSON *gf_json(const gf_settings *s);
