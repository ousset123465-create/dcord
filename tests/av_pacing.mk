# Call sound without holes (tests/audio_pacing.c, the real voice_audio.c) and a Go Live whose viewers get a keyframe
# after a gap (tests/stream_resume.c, the real stream.c). Included by the Makefile.
#   make av-pacing      both, with their output
.PHONY: av-pacing
$(HOST_BUILD)/tests/audio_pacing.o: src/voice_audio.c src/voice_audio.h | build/build_config.h
$(HOST_BUILD)/tests/stream_resume.o: src/stream.c | build/build_config.h
$(HOST_BUILD)/audio-pacing-test: $(HOST_BUILD)/tests/audio_pacing.o $(filter-out %/src/voice_audio.o,$(VR_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)
$(HOST_BUILD)/stream-resume-test: $(HOST_BUILD)/tests/stream_resume.o $(filter-out %/src/stream.o %/src/main.o,$(HOST_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

av-pacing: $(HOST_BUILD)/audio-pacing-test $(HOST_BUILD)/stream-resume-test
	./$(HOST_BUILD)/audio-pacing-test
	./$(HOST_BUILD)/stream-resume-test
