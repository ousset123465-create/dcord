# The call grid's layout and the camera / screen share tiles (tests/call_layout.cpp), and the watched
# stream's quality up to 1080p (tests/video_watch.cpp). Included by the Makefile.
$(HOST_BUILD)/call-layout-test: tests/call_layout.cpp app/src/discord/call_grid.hpp app/src/discord/video_badge.hpp app/src/discord/model.hpp
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Iapp/src -o $@ $<

$(HOST_BUILD)/video-watch-test: tests/video_watch.cpp app/src/discord/video_viewer.hpp src/video_watch.h src/video_frame.h src/video_orient.h
	@mkdir -p $(@D)
	$(CXX) $(HOST_LDFLAGS) $(HOST_CXXFLAGS) -std=c++20 -O2 -Wall -Wextra -Werror -g $(HOST_LEGACY_ASAN) -Iapp/src -o $@ $<
