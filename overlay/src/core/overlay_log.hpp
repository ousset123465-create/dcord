// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// overlay.log: one line per user-visible overlay event, written by the worker inside SceShellUI
// and by the core when it handles one of the overlay's commands (src/overlay.c overlay_log), so a
// press on the console can be followed from the pad to Discord in one file.
//   2026-11-30 21:04:05.123Z mono=1234567 worker: PANEL open
//   2026-11-30 21:04:05.340Z mono=1234784 core: cmd mute -> 0
// The time is UTC (CLOCK_REALTIME); mono is CLOCK_MONOTONIC in ms, the same clock in both
// processes, so the order holds even when the wall clock is unset.
#include <cstdint>
#include <cstdio>
namespace overlay_log {
// The same file: ShellUI sees /data as /user/data.
constexpr const char* worker_path="/user/data/dcord/overlay.log";
constexpr const char* core_path="/data/dcord/overlay.log";
// Days since 1970-01-01 to a civil date (H. Hinnant's algorithm): no libc time calls, so the
// worker imports nothing new.
inline void civil(std::int64_t days,int& y,unsigned& m,unsigned& d){
    days+=719468;
    const std::int64_t era=(days>=0?days:days-146096)/146097;
    const unsigned doe=unsigned(days-era*146097);
    const unsigned yoe=(doe-doe/1460+doe/36524-doe/146096)/365;
    const unsigned doy=doe-(365*yoe+yoe/4-yoe/100);
    const unsigned mp=(5*doy+2)/153;
    d=doy-(153*mp+2)/5+1;
    m=mp<10?mp+3:mp-9;
    y=int(std::int64_t(yoe)+era*400+(m<=2?1:0));
}
// "YYYY-MM-DD hh:mm:ss.mmmZ mono=N who: " into out; the length, or -1.
inline int stamp(char* out,std::size_t cap,std::int64_t sec,long ms,std::uint64_t mono,const char* who){
    if(!out||!cap)return -1;
    if(sec<0)sec=0;
    if(ms<0||ms>999)ms=0;
    const std::int64_t days=sec/86400;const unsigned rest=unsigned(sec%86400);
    int y=1970;unsigned m=1,d=1;civil(days,y,m,d);
    const int n=std::snprintf(out,cap,"%04d-%02u-%02u %02u:%02u:%02u.%03ldZ mono=%llu %s: ",y,m,d,rest/3600,(rest/60)%60,
        rest%60,ms,(unsigned long long)mono,who?who:"?");
    return n<0||std::size_t(n)>=cap?-1:n;
}
}
