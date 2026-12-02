# A call behind a game: the real op 15 sender (tests/voice_wants.c) and the real engine on a simulated
# clock (tests/focus_audio.c, with the host FFmpeg's decoders). Included by the Makefile.
#   make focus-audio      both, with their output
.PHONY: focus-audio
$(HOST_BUILD)/tests/voice_wants.o: src/voice.c src/video_policy.h tests/sfu_wants.h | build/build_config.h
$(HOST_BUILD)/voice-wants-test: $(HOST_BUILD)/tests/voice_wants.o $(filter-out %/tests/selftest.o %/src/voice.o,$(patsubst %.c,$(HOST_BUILD)/%.o,$(SELFTEST_SRC)))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

FOCUS_AUDIO_OBJ := $(filter-out %/tests/selftest.o %/src/voice_audio.o %/src/video_decode.o,$(patsubst %.c,$(HOST_BUILD)/%.o,$(SELFTEST_SRC)))
$(HOST_BUILD)/tests/focus_audio.o: src/voice_audio.c src/video_policy.h | build/build_config.h
$(HOST_BUILD)/focus-audio-test: $(HOST_BUILD)/tests/focus_audio.o src/video_decode.c $(FOCUS_AUDIO_OBJ)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -DHAVE_FFMPEG -I$(FFMPEG_HOST)/include -c src/video_decode.c -o $(HOST_BUILD)/focus_audio_vdec.o
	@$(HOST_CC) -o $@ $(HOST_BUILD)/focus_audio_vdec.o $(filter %.o,$^) $(FFMPEG_HOST)/lib/libavcodec.a $(FFMPEG_HOST)/lib/libavutil.a \
		$(HOST_DAVE_LINK) -lpthread -lm $(HOST_LDFLAGS)

focus-audio: $(HOST_BUILD)/voice-wants-test $(HOST_BUILD)/focus-audio-test
	./$(HOST_BUILD)/voice-wants-test
	./$(HOST_BUILD)/focus-audio-test
