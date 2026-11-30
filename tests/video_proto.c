// SPDX-License-Identifier: AGPL-3.0-or-later
// Host test for the video additions to src/voice_proto.c: the audio-only JSON stays byte for
// byte what it was, the video JSON has the documented fields, op 12 parses, and RTCP sealed
// with voice_gcm_seal_rtcp opens with voice_gcm_open_rtcp (8 clear bytes, +20 bytes).
// Built with -DAUDIO_ONLY against the original voice_proto.c, only the byte-identity part runs:
// both builds passing it shows the audio messages did not change.
#include "voice_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>

static int failures, checks;
#define CHECK(c)                                                                         \
    do {                                                                                 \
        checks++;                                                                        \
        if (!(c)) {                                                                      \
            failures++;                                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                 \
        }                                                                                \
    } while (0)

static int same(char *got, const char *want)
{
    int ok = got && strcmp(got, want) == 0;
    if (!ok)
        fprintf(stderr, "  got  %s\n  want %s\n", got ? got : "(null)", want);
    free(got);
    return ok;
}

static void test_audio_identical(void)
{
    CHECK(same(voice_json_identify("41", "2", "sess", "tok", 1),
               "{\"op\":0,\"d\":{\"server_id\":\"41\",\"user_id\":\"2\",\"session_id\":\"sess\",\"token\":\"tok\","
               "\"max_dave_protocol_version\":1}}"));
    CHECK(same(voice_json_select_udp("203.0.113.7", 50000, VOICE_MODE_GCM),
               "{\"op\":1,\"d\":{\"protocol\":\"udp\",\"data\":{\"address\":\"203.0.113.7\",\"port\":50000,"
               "\"mode\":\"aead_aes256_gcm_rtpsize\"}}}"));
    printf("ok   audio-only identify and select protocol: exact bytes\n");
}

#ifndef AUDIO_ONLY
static cJSON *parse_free(char *s)
{
    cJSON *j = cJSON_Parse(s);
    free(s);
    return j;
}

static void test_video_json(void)
{
    // video 0 through the new entry points is the same bytes as the old ones
    char *a = voice_json_identify("41", "2", "sess", "tok", 1);
    CHECK(same(voice_json_identify_video("41", "2", "sess", "tok", 1, 0), a));
    free(a);
    a = voice_json_select_udp("1.2.3.4", 9, VOICE_MODE_GCM);
    CHECK(same(voice_json_select_udp_video("1.2.3.4", 9, VOICE_MODE_GCM, 0), a));
    free(a);

    cJSON *j = parse_free(voice_json_identify_video("41", "2", "sess", "tok", 1, 1));
    cJSON *d = cJSON_GetObjectItem(j, "d");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(d, "video")));
    cJSON *s = cJSON_GetArrayItem(cJSON_GetObjectItem(d, "streams"), 0);
    CHECK(s && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(s, "type")), "video"));
    CHECK(s && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(s, "rid")), "100"));
    CHECK(s && cJSON_GetNumberValue(cJSON_GetObjectItem(s, "quality")) == 100);
    CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(d, "max_dave_protocol_version")) == 1);
    cJSON_Delete(j);

    j = parse_free(voice_json_select_udp_video("1.2.3.4", 9, VOICE_MODE_GCM, 1));
    d = cJSON_GetObjectItem(j, "d");
    cJSON *codecs = cJSON_GetObjectItem(d, "codecs");
    CHECK(cJSON_GetArraySize(codecs) == 2);
    cJSON *o = cJSON_GetArrayItem(codecs, 0), *v = cJSON_GetArrayItem(codecs, 1);
    CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(o, "name")), "opus"));
    CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(o, "type")), "audio"));
    CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(o, "payload_type")) == 120);
    CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(o, "priority")) == 1000);
    CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(v, "name")), "H264"));
    CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(v, "type")), "video"));
    CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(v, "payload_type")) == 101);
    CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(v, "rtx_payload_type")) == 102);
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(v, "encode")));
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(v, "decode")));
    CHECK(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(d, "data"), "mode")),
                  VOICE_MODE_GCM));
    cJSON_Delete(j);

    CHECK(same(voice_json_video_off(4242),
               "{\"op\":12,\"d\":{\"audio_ssrc\":4242,\"video_ssrc\":0,\"rtx_ssrc\":0,\"streams\":[]}}"));
    CHECK(same(voice_json_sink_wants_any(100), "{\"op\":15,\"d\":{\"any\":100}}"));
    printf("ok   video identify/select/op 12 off/op 15 shapes\n");
}

static void test_op12_parse(void)
{
    cJSON *d = cJSON_Parse("{\"user_id\":\"123456789012345678\",\"audio_ssrc\":11,\"video_ssrc\":12,"
                           "\"rtx_ssrc\":13,\"streams\":[{\"type\":\"video\",\"rid\":\"50\",\"ssrc\":12,"
                           "\"rtx_ssrc\":13,\"active\":true,\"quality\":50},{\"type\":\"video\",\"rid\":\"100\","
                           "\"ssrc\":14,\"rtx_ssrc\":15,\"active\":false,\"quality\":100},{\"rid\":\"x\"}]}");
    voice_video_user u;
    CHECK(voice_op12_parse(d, &u) == 0);
    CHECK(!strcmp(u.user_id, "123456789012345678") && u.audio_ssrc == 11 && u.video_ssrc == 12 && u.rtx_ssrc == 13);
    CHECK(u.n_streams == 2); // the third has no ssrc
    CHECK(!strcmp(u.streams[0].rid, "50") && u.streams[0].ssrc == 12 && u.streams[0].active == 1 &&
          u.streams[0].quality == 50);
    CHECK(u.streams[1].ssrc == 14 && u.streams[1].rtx_ssrc == 15 && u.streams[1].active == 0);
    CHECK(voice_video_user_on(&u));
    cJSON_Delete(d);

    d = cJSON_Parse("{\"user_id\":\"7\",\"audio_ssrc\":11,\"video_ssrc\":0,\"streams\":[]}");
    CHECK(voice_op12_parse(d, &u) == 0 && !voice_video_user_on(&u) && u.n_streams == 0);
    cJSON_Delete(d);
    d = cJSON_Parse("{\"audio_ssrc\":11}");
    CHECK(voice_op12_parse(d, &u) != 0); // no user
    cJSON_Delete(d);
    d = cJSON_Parse("{\"user_id\":\"1234567890123456789012345678901234\"}");
    CHECK(voice_op12_parse(d, &u) != 0); // too long for the id buffer
    cJSON_Delete(d);
    printf("ok   op 12 parse: ssrcs, 2 streams (rid/ssrc/rtx/active/quality), camera on/off, bad input\n");
}

static void test_rtcp_seal(void)
{
    uint8_t key[32];
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)(i * 7 + 1);
    const uint8_t pli[12] = {0x81, 206, 0, 2, 1, 2, 3, 4, 0xa0, 0xb0, 0xc0, 0xd0};
    uint8_t sealed[64], opened[64];
    size_t n = voice_gcm_seal_rtcp(key, 0x01020304, pli, sizeof pli, sealed, sizeof sealed);
    CHECK(n == sizeof pli + 20);
    CHECK(!memcmp(sealed, pli, 8));               // header + sender SSRC in the clear
    CHECK(memcmp(sealed + 8, pli + 8, 4) != 0);   // the media SSRC encrypted
    CHECK(sealed[n - 4] == 1 && sealed[n - 1] == 4); // the counter, big-endian, last
    CHECK(voice_gcm_open_rtcp(key, sealed, n, opened, sizeof opened) == sizeof pli);
    CHECK(!memcmp(opened, pli, sizeof pli));
    sealed[3] ^= 1; // the clear header is authenticated
    CHECK(voice_gcm_open_rtcp(key, sealed, n, opened, sizeof opened) == 0);
    CHECK(voice_gcm_seal_rtcp(key, 1, pli, 7, sealed, sizeof sealed) == 0); // shorter than the clear part
    CHECK(voice_gcm_seal_rtcp(key, 1, pli, sizeof pli, sealed, 31) == 0);   // no room
    // RTP sealing is unchanged by the refactor: it still round-trips.
    const uint8_t rtp[16] = {0x80, 0x78, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 9, 8, 7, 6};
    n = voice_gcm_seal(key, 5, rtp, sizeof rtp, sealed, sizeof sealed);
    CHECK(n == sizeof rtp + 20 && !memcmp(sealed, rtp, 12));
    CHECK(voice_gcm_open(key, sealed, n, opened, sizeof opened) == sizeof rtp && !memcmp(opened, rtp, sizeof rtp));
    printf("ok   RTCP seal -> open round trip (8 clear bytes, +20), tamper rejected; RTP seal unchanged\n");
}
#endif

int main(void)
{
    test_audio_identical();
#ifndef AUDIO_ONLY
    test_video_json();
    test_op12_parse();
    test_rtcp_seal();
#endif
    printf("%s: %d checks, %d failed\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
