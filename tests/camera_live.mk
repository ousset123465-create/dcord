# A call with 20 to 40 cameras: pages, turns and the call screen (tests/video_live.cpp), and the real engine
# with the host FFmpeg's decoders (tests/camera_budget.c, with the focus audio test's objects: include this
# after tests/focus_audio.mk). Included by the Makefile.
#   make camera-live      both, with their output
.PHONY: camera-live
$(HOST_BUILD)/video-live-test: tests/video_live.cpp src/video_live.h app/src/discord/call_pages.hpp app/src/discord/call_grid.hpp \
		app/src/screens/voice.cpp app/src/screens/voice.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -ffunction-sections -fdata-sections \
		-Iapp/src -Wl,--gc-sections -o $@ $<

$(HOST_BUILD)/tests/camera_budget.o: src/voice_audio.c src/video_live.h src/video_policy.h | build/build_config.h
$(HOST_BUILD)/camera-budget-test: $(HOST_BUILD)/tests/camera_budget.o src/video_decode.c src/video_live.h $(FOCUS_AUDIO_OBJ)
	$(HOST_CC) $(HOST_CFLAGS) -Werror -DHAVE_FFMPEG -I$(FFMPEG_HOST)/include -c src/video_decode.c -o $(HOST_BUILD)/camera_budget_vdec.o
	@$(HOST_CC) -o $@ $(HOST_BUILD)/camera_budget_vdec.o $(filter %.o,$^) $(FFMPEG_HOST)/lib/libavcodec.a $(FFMPEG_HOST)/lib/libavutil.a \
		$(HOST_DAVE_LINK) -lpthread -lm $(HOST_LDFLAGS)

camera-live: $(HOST_BUILD)/video-live-test $(HOST_BUILD)/camera-budget-test
	./$(HOST_BUILD)/video-live-test
	./$(HOST_BUILD)/camera-budget-test
