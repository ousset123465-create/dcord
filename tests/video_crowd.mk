# 10 and more cameras (tests/video_crowd.c): the UI's upload budget, the crowd's simulcast layer, keyframe
# request pacing and one peer's recovery, each before and after. Pure policies, no FFmpeg. Included by the Makefile.
#   make video-crowd
.PHONY: video-crowd
$(HOST_BUILD)/video-crowd-test: tests/video_crowd.c src/video_upload.h src/video_live.h src/video_policy.h src/video_keyreq.h src/video_recover.h
	@mkdir -p $(@D)
	$(HOST_CC) $(HOST_SAN_FLAGS) -std=gnu11 -O1 -g -Wall -Wextra -Werror $(HOST_LEGACY_ASAN) -Isrc -o $@ tests/video_crowd.c -lm $(HOST_LDFLAGS)

test: $(HOST_BUILD)/video-crowd-test # make test runs it

video-crowd: $(HOST_BUILD)/video-crowd-test
	./$(HOST_BUILD)/video-crowd-test
