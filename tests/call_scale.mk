# A call of 2 to 20 people through the real engine (tests/call_scale.c, src/voice_audio.c): end-to-end voice delay
# per call size. Included by the Makefile.
#   make call-scale
.PHONY: call-scale
$(HOST_BUILD)/tests/call_scale.o: src/voice_audio.c src/voice_audio.h | build/build_config.h
$(HOST_BUILD)/call-scale-test: $(HOST_BUILD)/tests/call_scale.o $(filter-out %/src/voice_audio.o,$(VR_OBJ))
	@$(HOST_CC) -o $@ $^ $(HOST_DAVE_LINK) -lm $(HOST_LDFLAGS)

call-scale: $(HOST_BUILD)/call-scale-test
	./$(HOST_BUILD)/call-scale-test | grep -v '^\[discord\]'
