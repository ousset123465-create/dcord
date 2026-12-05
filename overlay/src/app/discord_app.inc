// SPDX-License-Identifier: GPL-3.0-or-later
#include "overlay_buttons.hpp"
#include "../core/hook_diagnostics.hpp"
#include "../../../src/settings_help_lookup.h"
#include "../../../src/overlay_lists.h" // lists.bin v1 decoder, the Discord volume's 5 % steps
// The Discord call overlay, laid out from the approved mockups (docs/overlay-plan.md,
// .impeccable/mocks/overlay/a-dock.png and c-glance.png; their 1672 px measures x 1.148).
// LIVE pill and trimmed card: tmp/mockups/live-pill-demo.html, at 1920x1080:
//  - the independent LIVE pill: flush in its chosen corner while live and the panel is
//    closed, with broadcast icon, duration, viewers and mic status (shared Tuned preset height).
//  - the talking-only card (C): up to three talkers, avatars, rings, names and bars;
//    no empty card. Its own corner has 31/34 px edge insets. When both share a corner,
//    the card sits 14 px inward from the pill. Bottom cards grow upward.
//  - the call panel (A): holding Options or custom buttons opens it on the right edge: the call and
//    its timer, up to four people (avatar, talking ring and bars, muted marks), the four
//    actions as tiles (Mute, Deafen, Go Live, Leave) and the button hints. D-pad left/right
//    or the stick moves, Cross acts, Circle closes. The game does not get those presses.
//  - the mini settings (mockups i-settings-tabs + h-settings-inline): Options in the panel
//    opens them (Options again, or Circle, goes back). Tabs Voice, Go Live, Overlay, Alerts,
//    Headset (L1/R1); up/down picks a row; Cross flips a toggle or opens a row's choices
//    inline (up/down, Cross picks, Circle closes); left/right moves a slider or the hold
//    time. Changes go to the core as set / bt commands.
//  - the keyboard (our own, over the panel's left): Triangle on the call page opens it for the
//    call's text chat. D-pad or stick moves, Cross types, Square erases, Triangle is a space,
//    L1/R1 move the caret, L2 is Shift (twice: caps lock), R2 sends (send.bin, the core posts
//    it), Circle closes it and keeps the draft. Three pages (lower/upper, symbols).
// - the tabs (mockups d-chat, e-mentions): Call, Chat and Mentions on the panel's top; L1/R1 switch
//   them (not in the settings). Chat is ONE chat the core picks (the call's text chat, the channel
//   last opened in the app, or a mention's); Triangle types in it, D-pad up/down scrolls. Mentions
//   lists the recent ones (up/down, Cross opens that chat). Both come from chat.bin:
//   H<TAB>kind<TAB>channel<TAB>title<TAB>sub<TAB>icon<TAB>unseen<TAB>focus<TAB>rev  (one per feed)
//   M<TAB>id<TAB>avatar<TAB>name<TAB>time<TAB>mine<TAB>text                       (the chat, oldest first)
//   N<TAB>id<TAB>channel<TAB>place<TAB>avatar<TAB>name<TAB>age<TAB>text          (mentions, newest first)
//   kind c a channel, d a DM, - no chat; records end in a newline, at most 16 KB.
// - the Voice tab (4th, L1/R1 like the others; docs/OVERLAY-CHANNELS.md): one server's voice channels
//   (who is in each, the one we are in marked), the servers, or the friends in a call; Square cycles
//   those three lists, up/down selects (four rows, scrolling), Cross joins (the core leaves the call,
//   joins, and goes back when that fails) or shows that server's channels. From lists.bin
//   (src/overlay_lists.h has the format); commands "join <guild|0> <channel>", "guild <id>", "lists".
// Art: app/assets/overlay (overlay/tools/overlay_art.py, sizes shared with this file).
// Avatars: round PNGs the core keeps in the overlay's av/ folder.
//
// The core's line (src/overlay.c), at most 2047 bytes, fields split by '|':
//   3|<state>|<me>|<glance>|<live>|<viewers>|<call>|<timer>|<quality>|<settings>|<headsets>|<people>|<audio>|<talk>
//   state  c in a call, j joining, - none, x the core quit (nothing opens)
//   me     o mic on, m muted (user or system UMM), d deafened
//   glance 1 show the talking card               live  Go Live's time, "" when off
//   settings  kSettings values, dot-separated; slots 14 overlay_open, 15 overlay_combo, 16 overlay_mute_chord,
//             17 discord_volume (0..100) appended
//             extra slots ignored; missing slots keep defaults
//   headsets  on~connected addr~addr^name;...
//   people id~avatar~name~flags,... (the call's join order since ovl35, never by who talks; flags[0] t talking, m muted, d deafened, -;
//          then optional media markers in any order: L Go Live (self_stream), C camera on
//          (self_video). A one-character flag (older cores) means neither; unknown ones are skipped.
//          docs/OVERLAY-VIDEO-STATUS.md. The overlay shows status only: watching is the app's.)
//   settings slot 18 overlay_video (0 off, 1 experimental still frames; docs/OVERLAY-VIDEO-STATUS.md)
//   audio  out_vid.out_pid.in_vid.in_pid;in:selected:choice.vid.pid~escaped-name,...;out:selected:...
//          optional trailing field; percent-escaped UTF-8 names, at most six options each
//          choice 0 is Automatic (<active device>), at most 39 UTF-8 bytes including closing parenthesis
//          legacy vid.pid prefixes remain readable
//   talk   ovl38, optional (an empty audio field comes first when there is none): everyone heard in the
//          call in the last 300 ms, "<user_id>.<level 1-5>,..." (src/overlay_lists.h ovl_talk_encode, 16 at
//          most, "" nobody). The call page marks those rows in place (ring, coral wash, the bars icon as a
//          level bar), held 0.75 s so words never blink a row; rows never reorder. Without the field (an
//          older core) the people's t flags mark the first eight.
// The worker is built without the C++ library: plain buffers only.

#include <cstdio>
#include <cstring>
#include "live_pill.hpp"
#include <sys/stat.h>
#include <time.h>
#ifndef LIVE_PILL_DIR
#define LIVE_PILL_DIR "/user/data/dcord/overlay/pill"
#endif
#ifndef OVERLAY_BUILD
#define OVERLAY_BUILD 0ULL // Host tests/previews; workers supply the source hash.
#endif

namespace oui { namespace app {

namespace {

constexpr const char* kArt="/user/data/homebrew/PPSA99072/assets/overlay/";
constexpr const char* kAvatars="/user/data/dcord/overlay/av/";

const Color kWhite{1,1,1,1};
const Color kText{0.93f,0.94f,0.96f,1};
const Color kDim{0.62f,0.65f,0.70f,1};
const Color kCoral{1.0f,0.478f,0.349f,1};
const Color kOnline{61.0f/255,220.0f/255,132.0f/255,1}; // App online token (#3ddc84).
const Color kLeaveInk{1.0f,0.42f,0.37f,1};

// GamePadButtons bits, read on 13.00 (worker.log "PAD down=", 2026-11-02/03).
constexpr std::uint32_t kLeft=0x1,kUp=0x2,kRight=0x4,kDown=0x8,kCircle=0x40,kCross=0x80,kOptionsButton=0x100,
                        kL1=0x400,kR1=0x800,kTriangle=0x20,kSquare=0x10,
                        kL2=0x1000,kR2=0x2000,kL3=0x4000,kR3=0x8000,kTouchpad=0x40000; // PSM enum; only Cross/L3/R3 calibration-proven
constexpr float kStickMove=0.6f,kStickRest=0.3f;

// A: the panel.
constexpr float kDockX=1324,kDockY=34,kDockW=568,kDockH=1002;
constexpr float kRowX=1347,kRowW=519,kRowH=132,kRowY=184,kRowStep=143,kAvatar=106;
constexpr float kTileW=122,kTileH=140,kTileStep=132;
constexpr int kRows=4,kTiles=4;
// C: the talking card.
constexpr float kCardX=1574,kCardY=34,kCardW=315,kCardPadding=28;
constexpr int kTalkRows=3;

// The mini settings, in the core line's order (src/overlay.c compose). Values index names
// (or, with no names, show value*scale with a unit).
struct Setting { const char* title; const char* key; int min,max; const char* const* names; int scale; const char* unit; int step=1; };
constexpr const char* kQualities[]={"720p \xc2\xb7 30 fps","720p \xc2\xb7 60 fps","1080p \xc2\xb7 30 fps","1080p \xc2\xb7 60 fps"};
constexpr const char* kCardModes[]={"Off","While someone talks","Always"};
constexpr const char* kCorners[]={"Top left","Top right","Bottom left","Bottom right"};
constexpr const char* kPlaces[]={"Top right","Top left","Bottom right","Bottom left","Middle right","Middle left"};
constexpr const char* kOpenModes[]={"Hold Options","Custom buttons"};
constexpr const char* kOnOff[]={"Off","On"};
constexpr const char* kVideoModes[]={"Off","Thumbnails only","Full"};
constexpr const char* kServer[]={"Off","Follow Discord","All messages"};
constexpr const char* kQuiet[]={"Off","22:00 \xe2\x80\x93 07:00","23:00 \xe2\x80\x93 08:00","00:00 \xe2\x80\x93 08:00","21:00 \xe2\x80\x93 06:00"};
// Low latency: hands-free in calls (less delay, phone-quality sound).
constexpr const char* kCallModes[]={"High quality","Low latency"};
// The mute chord (worker poll_mute_chord), held 0.4 s with the panel closed; the game still gets
// these presses. Values index kMuteMasks (GamePadButtons bits).
constexpr const char* kMuteChords[]={"Off","Options + Square","L3 + R3","L1 + R1 + Square"};
constexpr std::uint32_t kMuteMasks[]={0,0x100|0x10,0x4000|0x8000,0x400|0x800|0x10};
// parked: no Go Live method row; restore only with core backend/prefs gates.
// Wire slots remain unchanged (src/overlay.c keys).
constexpr Setting kSettings[]={
    {"Stream quality","golive_quality",0,3,kQualities,0,nullptr},
    {"Microphone volume","mic_gain",0,10,nullptr,20,"%"},
    {"Call volume","call_volume",0,10,nullptr,20,"%"},
    {"Speaker card","overlay_glance",0,2,kCardModes,0,nullptr},
    {"Position","overlay_pos",0,5,kPlaces,0,nullptr}, // legacy wire slot; no longer shown
    {"Button hold time","overlay_hold",0,12,nullptr,0,"s"}, // 0.3 s + tenths
    {"DMs and mentions","notify_dm",0,1,kOnOff,0,nullptr},
    {"Server messages","notify_server",0,2,kServer,0,nullptr},
    {"Notifications while gaming","notify_system",0,1,kOnOff,0,nullptr},
    {"Quiet hours","quiet_hours",0,4,kQuiet,0,nullptr},
    {"Bluetooth call mode","bt_handsfree",0,1,kCallModes,0,nullptr},
    {"Live badge position","overlay_pill_corner",0,3,kCorners,0,nullptr},
    {"Speaker card position","overlay_card_corner",0,3,kCorners,0,nullptr},
    {"Headset volume","headset_volume",0,10,nullptr,10,"%"},
    {"Overlay button","overlay_open",0,1,kOpenModes,0,nullptr},
    {"Custom buttons","overlay_combo",0,1048575,nullptr,0,""},
    {"Mute buttons","overlay_mute_chord",0,3,kMuteChords,0,nullptr},
    {"Discord volume","discord_volume",0,100,nullptr,1,"%",5}, // the call's voices only (voice_audio.c play)
    // The app's Settings own this row (experimental, default off); the panel only reads it.
    {"Video in overlay (experimental)","overlay_video",0,1,kOnOff,0,nullptr},
    // The one video switch (src/video_policy.h), the same row as the app's Settings > Voice.
    {"Video feeds","video_mode",0,2,kVideoModes,0,nullptr},
};
constexpr int kSettingCount=int(sizeof kSettings/sizeof *kSettings);
constexpr int kInput=-3,kOutput=-4; // dynamic call devices, sharing the choice widgets
constexpr int kHeadset=-1;   // the headset row: the paired headsets and Disconnect
constexpr int kBluetooth=-2; // Bluetooth on or off (the adapter)
constexpr int kPillCorner=11,kCardCorner=12;
constexpr int kHeadsetVolume=13,kOpenMode=14,kOpenCombo=15,kMuteChord=16,kDiscordVolume=17,kOverlayVideo=18,kVideoMode=19,kSetButtons=-5;
constexpr int kCallMode=10;  // Other headsets always use hands-free in calls.
// The tabs and their rows (kSettings indexes).
struct Tab { const char* name; float w; int rows[6]; int count; };
constexpr Tab kTabs[]={
    // Discord volume took Headset volume's row here (six rows at most); that one went to Headset.
    {"Voice",76,{1,2,kDiscordVolume,kInput,kOutput,kMuteChord},6},
    {"Go Live",92,{0,kVideoMode},2}, // the video tab: stream quality, and the video feeds switch
    {"Overlay",80,{kOpenMode,kSetButtons,5,3,kCardCorner,kPillCorner},6},
    // Notifications needs ~124 px at 18 px; the fixed strip has room for 76.
    {"Alerts",76,{6,7,8,9},4},
    {"Headset",96,{kHeadsetVolume,kCallMode},2},
};
constexpr int kTabCount=int(sizeof kTabs/sizeof *kTabs),kSettingRows=6,kOptions=6,kSliders=3;
constexpr float kTabY=150,kItemY=214,kItemH=62,kItemStep=70,kOptionH=48;
enum class Kind{choice,toggle,slider,stepper,action};
Kind kind_of(int s){
    if(s==kSetButtons)return Kind::action;
    if(s==kBluetooth)return Kind::toggle;
    if(s==kHeadset||s==kInput||s==kOutput)return Kind::choice;
    const Setting& set=kSettings[s];
    if(set.names==kOnOff)return Kind::toggle;
    if(set.names)return Kind::choice;
    return set.unit[0]=='s'?Kind::stepper:Kind::slider;
}

struct Person { char id[24]; char avatar[64]; char name[64]; char flag; bool live=false,cam=false; };

// ---- call media status (status only; docs/OVERLAY-VIDEO-STATUS.md) --------------------------
// A person's flags field: flags[0] as before, then the media markers L (Go Live) and C (camera).
struct MediaFlags { char base='-'; bool live=false,cam=false; };
MediaFlags decode_person_flags(const char* s){
    MediaFlags f;
    if(!s||!*s)return f;
    f.base=*s;
    for(int i=1;i<8&&s[i];i++){if(s[i]=='L')f.live=true;else if(s[i]=='C')f.cam=true;}
    return f;
}
// The reference encoder (the core's compose writes the same bytes): 1 to 3 characters + NUL.
// Used by the host tests only; the console build never calls it (clang -Werror,-Wunused-function).
[[maybe_unused]] int encode_person_flags(char base,bool live,bool cam,char* out,std::size_t cap){
    if(cap<4)return 0;
    int n=0;
    out[n++]=base=='t'||base=='m'||base=='d'?base:'-';
    if(live)out[n++]='L';
    if(cam)out[n++]='C';
    out[n]=0;
    return n;
}
const char* media_badge(const Person& p){
    return p.live&&p.cam?"LIVE \xc2\xb7 CAM":p.live?"LIVE":p.cam?"CAM":"";
}

// ---- experimental still frames (pref overlay_video, default off) ---------------------------------
// The app-side writer (not implemented yet) keeps the newest decoded frame of a person as a scaled
// PNG (320x180, at most once a second) at kFrameDir video-<user_id>.png, written to a temp name and
// renamed. The panel only stat()s it, at most once a second, and only while the pref is on, the panel
// shows the call page and a person with a camera or a stream is focused. Missing, empty or older than
// kFrameStaleS: the normal status badge instead. Loading the PNG is the engine's set_image.
#ifndef OVERLAY_FRAME_DIR
#define OVERLAY_FRAME_DIR "/user/data/dcord/overlay/"
#endif
constexpr const char* kFrameDir=OVERLAY_FRAME_DIR;
constexpr std::uint64_t kFramePollMs=1000;
constexpr long long kFrameStaleS=3;
enum class Frame { off, missing, stale, fresh };
using FrameStat=bool(*)(const char* path,long long& mtime_s);
using WallClock=long long(*)();
bool real_frame_stat(const char* p,long long& mtime_s){
    struct stat s;
    if(stat(p,&s)!=0||!S_ISREG(s.st_mode)||s.st_size<=0)return false;
    mtime_s=(long long)s.st_mtime;
    return true;
}
long long real_wall_s(){timespec t{};clock_gettime(CLOCK_REALTIME,&t);return (long long)t.tv_sec;}
FrameStat frame_stat=real_frame_stat; // host tests swap these
WallClock frame_wall=real_wall_s;
// The frame's path for a user id (digits only, 1..23 of them, as the core's ids): false otherwise.
bool frame_path(const char* user,char* out,std::size_t cap){
    const std::size_t n=user?std::strlen(user):0;
    if(n<1||n>23)return false;
    for(std::size_t i=0;i<n;i++)if(user[i]<'0'||user[i]>'9')return false;
    const int w=std::snprintf(out,cap,"%svideo-%s.png",kFrameDir,user);
    return w>0&&std::size_t(w)<cap;
}
// Fresh: written within kFrameStaleS of now (a clock a little behind the writer's still counts).
Frame classify_frame(bool found,long long mtime_s,long long now_s){
    if(!found)return Frame::missing;
    const long long age=now_s-mtime_s;
    return age>kFrameStaleS||age<-kFrameStaleS?Frame::stale:Frame::fresh;
}
struct FramePoll {
    char user[24]="";
    std::uint64_t next_ms=0;   // the engine's ms of the next allowed stat
    long long mtime=-1;        // the fresh frame's mtime (s), -1 none
    Frame state=Frame::off;
    unsigned stats=0;          // stat() calls made (tests: none while off)
};
// One look: true when what the panel shows changed (state, person, or a newer fresh frame). Off or
// nobody focused: no file access at all. At most one stat per kFramePollMs whatever the focus does.
bool poll_frame(FramePoll& p,bool enabled,const char* user,std::uint64_t now_ms){
    if(!enabled||!user||!*user){
        const bool changed=p.state!=Frame::off;
        p.user[0]=0;p.mtime=-1;p.state=Frame::off;
        return changed;}
    bool changed=false;
    if(std::strcmp(p.user,user)){
        std::snprintf(p.user,sizeof p.user,"%s",user);
        changed=p.state!=Frame::missing||p.mtime!=-1;
        p.state=Frame::missing;p.mtime=-1;}
    else if(p.state==Frame::off){p.state=Frame::missing;changed=true;}
    if(now_ms<p.next_ms)return changed;
    p.next_ms=now_ms+kFramePollMs;
    char at[160];long long m=0;
    const bool found=frame_path(user,at,sizeof at)&&(++p.stats,frame_stat(at,m));
    const Frame s=classify_frame(found,m,frame_wall());
    const long long mt=s==Frame::fresh?m:-1;
    changed=changed||s!=p.state||mt!=p.mtime;
    p.state=s;p.mtime=mt;
    return changed;
}
// The chat feed (chat.bin).
constexpr int kMsgMax=20,kMenMax=10;
struct Msg { char id[24],avatar[64],name[40],time[12],text[140]; bool mine; };
struct Men { char id[24],chan[24],place[80],avatar[64],name[40],age[8],text[140]; };
struct Chat {
    char kind='-',chan[24]="",title[72]="",sub[72]="",icon[64]="",focus[24]="";
    int unseen=0;
    Msg msgs[kMsgMax]; int n=0;
    Men men[kMenMax]; int nmen=0;
};
struct AudioOption { int choice=0,vid=0,pid=0; char name[40]="Automatic"; };
struct AudioList { int count=1,selected=0; AudioOption options[kOptions]; };
struct State {
    char state='-', me='o';
    bool glance=false;
    char live[16]="", call[64]="", timer[16]="", quality[32]="";
    int viewers=0;
    int set[kSettingCount]={0,5,5,1,0,3,1,1,1,0,0,1,1,10,0,0,0,100,0}; // mute chord off until the core sends it; Discord volume 100 %; overlay video off
    bool bt_on=false,airpods=false; // airpods: Call mode applies (others are hands-free in calls)
    char connected[18]="";
    char dev_addr[4][18]={}, dev_name[4][40]={};
    int devices=0;
    AudioList audio[2]={{2,0,{{0,0,0,"Automatic"},{1,0,0,"TV / Controller"}}},
                        {2,0,{{0,0,0,"Automatic"},{1,0,0,"TV / Controller"}}}};
    int audio_vid[2]{},audio_pid[2]{}; bool audio_wire=false;
    Person people[8];
    int count=0;
    // ovl38: the talk field (14th, optional): everyone heard in the call with a level 1..5. talk_wire: the
    // core sends the field (then it is the whole truth, also when empty); an older core: the t flags only.
    ovl_talker talk[OVL_TALK_MAX]={}; int ntalk=0; bool talk_wire=false;
};

State st;
Chat chat;
// A change the core has not confirmed yet wins over its lines for a moment (fast slider
// presses otherwise step back to a value from a line already on its way).
struct Pending { int value=0; std::uint64_t until=0; };
Pending pending[kSettingCount+1]; // the last: Bluetooth on/off
struct AudioPick { bool active=false; int direction=0; AudioOption device; std::uint64_t next=0,until=0; } audio_pick;
std::uint64_t frame_now=0;
std::uint64_t alive_at=0; char seen[2048]=""; // the last line without its beat
// the frame of the core's last line: it changes every second (the beat)
constexpr std::uint64_t kStaleFrames=60*10; // 10 s without one: the core crashed or was killed
constexpr std::uint64_t kPendingFrames=90; // 1.5 s at 60 fps
bool open=false;
int focus=0;      // the focused tile
bool settings_help=false;
bool settings=false; // the panel shows the mini settings
int tab=0,row=0;  // the settings' open tab and focused row
bool recording=false,record_release=false;
ButtonRecorder recorder;
int combo_save=0,recorded_combo=0; // 1 waiting for mask echo, 2 waiting for mode echo
std::uint64_t combo_next=0,combo_deadline=0;
const char* combo_status="";
void* combo_note[8]={};
bool expanded=false; // the focused row's choices are open
int option=0;     // the focused choice
int stick=0;      // the stick's last direction: -1 left, 1 right, 0 at rest
int page=0;       // the tab: 0 Call, 1 Chat, 2 Mentions, 3 Voice
constexpr int kPages=6,kMsgRows=4; // Call, Chat, Mentions, Voice, Activity, Friends (ovl35)
int scroll=0;     // Chat: how many messages newer than the last row shown
int men_sel=0,men_top=0; char men_id[24]=""; // Mentions: the selected one (kept by id) and the first row shown
char last_focus[24]="";
char pend_chan[24]="",pend_title[72]="",pend_sub[72]=""; // Open chat asked for: the Chat tab waits for it
std::uint64_t pend_until=0;
constexpr std::uint64_t kPendFrames=60*4;
// The Voice tab (lists.bin): what the core sent, the list shown and each list's selection (kept by id).
ovl_lists vlists; bool lists_ok=false;
constexpr int kVoiceModes=2; // ovl35: the friends in voice moved to their own tab (Activity)
const char* const kVoiceModeNames[kVoiceModes]={"Channels","Servers"};
int vmode=0; // 0 the server's voice channels, 1 the servers
int vsel[kVoiceModes]={},vtop[kVoiceModes]={}; char vsel_id[kVoiceModes][24]={};
char vpend[24]="",gpend[24]=""; // a join asked for (its channel), a server asked for
std::uint64_t vpend_until=0,gpend_until=0;
constexpr std::uint64_t kJoinFrames=60*30,kGuildFrames=60*4;
// ovl35: the Channels list is a tree. Every voice channel of the server is a row (empty ones too); an
// expanded one is followed by a row for each person in it (the core's U records, in join order).
// Triangle (or Right / Left) expands and collapses; Cross joins the channel of the row. Channel ids
// are global, so the set of expanded ones is each server's own and survives switching servers.
constexpr int kExpandMax=48,kServerMemory=8;
char vexp[kExpandMax][24]={}; int nvexp=0;  // expanded channels, oldest first
struct VRow{int ch,mem;};                    // index into vlists.v, and into vlists.m (-1: the channel's own row)
VRow vrows[OVL_MAX_CHANNELS+OVL_MAX_MEMBERS]; int nvrows=0;
char vsel_member[24]="";                     // the selected person row's user ("" on a channel row)
struct ServerPick{char guild[24],chan[24];}; // the channel last selected in each server, newest first
ServerPick vpicks[kServerMemory]={};
// ovl35: the Activity tab (page 4: the friends in voice, lists.bin F records) and a friend's profile
// card (Triangle on a friend; Circle goes back to the list). Selections are kept by user id.
constexpr int kActivityPage=4;
int asel=0,atop=0; char asel_id[24]="";
char prof[24]=""; // the friend whose profile shows ("" none)
// ovl35: the Friends tab (page 5: every friend, lists.bin P records, in the core's order).
constexpr int kFriendsPage=5;
int fsel=0,ftop=0; char fsel_id[24]="";
char fnote[72]=""; std::uint64_t fnote_until=0; // "Calling Mira..." and the like, under the title for a few seconds
// ovl37: the call page lists EVERYONE in the call. The core's line carries eight people at most (it has
// the talking flags); lists.bin's K records carry all of them (up to OVL_MAX_CALL) with this console's
// volume and "muted for me". crowd is the K list with the line's talking flags merged in, or the line's
// people when there are no K records (an older core, lists.bin not read yet). The rows are a window of
// kRows over it (ptop: the first one shown); every person can take the focus (focus kTiles + index).
struct Caller { Person p; int volume=100; bool muted_me=false; };
Caller crowd[OVL_MAX_CALL]; int ncrowd=0;
int ptop=0;       // the first person row shown
int tile_last=0;  // the tile the focus left to go up into the people (Down past the last one comes back)
int stick_y=0;    // the stick's last vertical direction: -1 up, 1 down, 0 at rest
// ovl38 (console report "8 listed, 15 in the call"): the core, lists.bin and this panel list everyone once
// K records arrive (tested with 20). Eight is the line's own limit (kLinePeople), so eight listed means
// the panel has no K records: it then says "8+" (not "8"), notes it once a call in overlay.log, and asks
// the core for lists.bin ("lists"), instead of looking like a complete list.
constexpr int kLinePeople=8;
bool crowd_line_only=false; // crowd is the line's people and the line is full: there may be more
bool line_only_noted=false; // logged and asked once this call
void build_crowd(){
    ncrowd=0;crowd_line_only=false;
    if(st.state!='c'&&st.state!='j'){line_only_noted=false;return;}
    if(lists_ok&&vlists.nk>0){
        for(int i=0;i<vlists.nk&&ncrowd<OVL_MAX_CALL;i++){
            const ovl_caller& k=vlists.k[i];Caller& c=crowd[ncrowd++];c=Caller{};
            std::snprintf(c.p.id,sizeof c.p.id,"%s",k.user);
            std::snprintf(c.p.avatar,sizeof c.p.avatar,"%s",k.avatar);
            std::snprintf(c.p.name,sizeof c.p.name,"%s",k.name);
            const MediaFlags f=decode_person_flags(k.flags);
            c.p.flag=f.base=='m'||f.base=='d'?f.base:'-';c.p.live=f.live;c.p.cam=f.cam;
            c.volume=k.volume;c.muted_me=k.muted!=0;
            for(int j=0;j<st.count;j++)if(!std::strcmp(st.people[j].id,k.user)){ // the line is newer on talking
                if(st.people[j].flag=='t')c.p.flag='t';
                if(!c.p.avatar[0])std::snprintf(c.p.avatar,sizeof c.p.avatar,"%s",st.people[j].avatar);
                break;}
        }
        return;}
    for(int i=0;i<st.count&&ncrowd<OVL_MAX_CALL;i++){Caller& c=crowd[ncrowd++];c=Caller{};c.p=st.people[i];}
    crowd_line_only=st.count>=kLinePeople;
}
// ovl38: who is speaking, shown IN PLACE on each row (never by moving rows: in ovl35 a "talkers first"
// order moved rows under the cursor). A mark per user id, from the line's talk field (everyone in the call,
// with a level) or, from an older core, the line's t flags. Hysteresis: a mark goes on at once (the core
// already needs a decoded frame within 300 ms) and stays on until kTalkHoldFrames after the last time the
// person was heard, so the gaps between words never blink a row. The level rises at once and falls one step
// a feed (200 ms). Marks never touch crowd, focus or ptop: scrolling and the cursor do not see them.
struct TalkMark { char user[24]=""; std::uint64_t heard=0; int level=0; };
TalkMark tmarks[OVL_MAX_CALL]; int ntmarks=0;
constexpr std::uint64_t kTalkHoldFrames=45; // 0.75 s at 60 frames
const Color kTalkWash{1.0f,0.86f,0.80f,1};  // the row's background while its person speaks (coral wash)
TalkMark* talk_mark(const char* user,bool add){
    for(int i=0;i<ntmarks;i++)if(!std::strcmp(tmarks[i].user,user))return &tmarks[i];
    if(!add||ntmarks>=OVL_MAX_CALL||!user[0])return nullptr;
    TalkMark& m=tmarks[ntmarks++];m=TalkMark{};std::snprintf(m.user,sizeof m.user,"%s",user);return &m;
}
[[maybe_unused]] bool talking_now(const char* user){const TalkMark* m=talk_mark(user,false);return m&&frame_now<m->heard+kTalkHoldFrames;}
int talk_level(const char* user){const TalkMark* m=talk_mark(user,false);return m&&frame_now<m->heard+kTalkHoldFrames?m->level:0;}
void hear(const char* user,int level){
    TalkMark* m=talk_mark(user,true);if(!m)return;
    const int fall=m->level>1?m->level-1:1;
    m->level=level>fall?level:fall; // up at once, down a step a feed
    m->heard=frame_now;
}
// on_text, after parse: this line's speakers.
void note_talkers(){
    if(st.state!='c'&&st.state!='j'){ntmarks=0;return;}
    for(int i=0;i<ntmarks;i++){ // not heard in this line: the level steps down while the mark holds
        bool now=false;
        if(st.talk_wire){for(int k=0;k<st.ntalk&&!now;k++)now=!std::strcmp(st.talk[k].user,tmarks[i].user);}
        else for(int k=0;k<st.count&&!now;k++)now=st.people[k].flag=='t'&&!std::strcmp(st.people[k].id,tmarks[i].user);
        if(!now&&tmarks[i].level>1)--tmarks[i].level;}
    if(st.talk_wire)for(int i=0;i<st.ntalk;i++)hear(st.talk[i].user,st.talk[i].level);
    else for(int i=0;i<st.count;i++)if(st.people[i].flag=='t')hear(st.people[i].id,3); // an older core: no level
}
// on_tick: a mark whose hold ran out goes (the rows redraw once then, not every frame).
bool expire_talk(){
    bool gone=false;
    for(int i=0;i<ntmarks;)if(frame_now>=tmarks[i].heard+kTalkHoldFrames){tmarks[i]=tmarks[--ntmarks];gone=true;}else ++i;
    return gone;
}
// on_text: a full line and no K records (lists.bin not read, empty, or from a core without them).
void note_line_only(Builder& b){
    if(!crowd_line_only||line_only_noted)return;
    line_only_noted=true;
    char line[160];
    std::snprintf(line,sizeof line,"CALL list from the line only: %d people shown, no K records yet (lists_ok=%d nk=%d); asked for lists",
                  ncrowd,lists_ok?1:0,lists_ok?vlists.nk:-1);
    b.log(line);b.send("lists");
}
// ovl37: a person's actions (Cross on their row): Mute for me, Volume (0..200 %, this console's playback
// of them, user_audio.h; Discord is not told), and Watch in app when they stream or have a camera on.
// Drawn with the mini settings' row, toggle and slider widgets (no new widgets: the pool is 222 of 224).
bool psheet=false;   // the call page shows a person's actions
char puser[24]="";   // whose
int prow=0;          // the focused action
constexpr int kVolumeStep=10;
// ovl38: Mute for me and Volume, one record per user id (the console report: mute A, then mute B, and A
// showed unmuted again). ovl37 kept ONE pending slot for the whole call: B's press dropped A's, and the
// next feed that had not caught up (the 200 ms line, rebuilt from the last lists.bin) showed A as before.
// Now every person has their own record: the core's last K values (known) and what the panel asked and the
// core has not confirmed yet (want_*, kept for kUserPendFrames and asked again every kUserResendFrames:
// cmd.bin is one slot the core reads every 200 ms, so a command can be overwritten by the next one before it
// is read). Records follow the user id, not the row: a rebuilt or reordered list finds them again. A record
// goes only when its person is no longer in the call (a lists.bin without them) or we leave the call.
struct UserAudio {
    char user[24]="";
    bool known=false; int volume=100; bool muted=false; // the core's (K record)
    int want_volume=-1,want_muted=-1;                    // asked, not confirmed yet (-1: nothing)
    std::uint64_t until=0,next=0;                        // asking stops at until; asked again at next
};
UserAudio uaud[OVL_MAX_CALL]; int nuaud=0;
constexpr std::uint64_t kUserPendFrames=60*3,kUserResendFrames=30;
UserAudio* user_audio(const char* user,bool add){
    for(int i=0;i<nuaud;i++)if(!std::strcmp(uaud[i].user,user))return &uaud[i];
    if(!add||nuaud>=OVL_MAX_CALL||!user[0])return nullptr;
    UserAudio& u=uaud[nuaud++];u=UserAudio{};std::snprintf(u.user,sizeof u.user,"%s",user);return &u;
}
[[maybe_unused]] bool user_audio_known(const char* user){return user_audio(user,false)!=nullptr;}
[[maybe_unused]] bool user_audio_pending(const char* user){const UserAudio* u=user_audio(user,false);return u&&(u->want_volume>=0||u->want_muted>=0);}
// After build_crowd. fresh: lists.bin was just read, so its K records are the core's latest values: they
// update the records, confirm what was asked, and say who left. Then every row takes its person's record.
void sync_user_audio(bool fresh){
    if(st.state!='c'&&st.state!='j'){nuaud=0;return;} // not in a call: nothing to keep
    if(fresh&&lists_ok){
        for(int i=0;i<nuaud;){ // gone from the call: their record goes (swap with the last)
            bool here=false;
            for(int k=0;k<vlists.nk&&!here;k++)here=!std::strcmp(vlists.k[k].user,uaud[i].user);
            if(here)++i;else uaud[i]=uaud[--nuaud];}
        for(int k=0;k<vlists.nk;k++){
            UserAudio* u=user_audio(vlists.k[k].user,true);
            if(!u)continue;
            u->known=true;u->volume=vlists.k[k].volume;u->muted=vlists.k[k].muted!=0;
            if(u->want_volume==u->volume)u->want_volume=-1;
            if(u->want_muted==(u->muted?1:0))u->want_muted=-1;}
    }
    for(int i=0;i<nuaud;i++){UserAudio& u=uaud[i];if(frame_now>=u.until)u.want_volume=u.want_muted=-1;} // the core's value stands
    for(int i=0;i<ncrowd;i++){
        Caller& c=crowd[i];
        const UserAudio* u=user_audio(c.p.id,false);
        if(!u)continue;
        if(u->known){c.volume=u->volume;c.muted_me=u->muted;}
        if(u->want_volume>=0)c.volume=u->want_volume;
        if(u->want_muted>=0)c.muted_me=u->want_muted!=0;
    }
}
// on_tick: one unconfirmed value asked again (the one waiting longest; one command a tick, as cmd.bin holds one).
void resend_user_audio(Builder& b){
    UserAudio* due=nullptr;
    for(int i=0;i<nuaud;i++){UserAudio& u=uaud[i];
        if((u.want_volume>=0||u.want_muted>=0)&&frame_now<u.until&&frame_now>=u.next&&(!due||u.next<due->next))due=&u;}
    if(!due)return;
    char command[48];
    if(due->want_muted>=0)std::snprintf(command,sizeof command,"umute %s %d",due->user,due->want_muted);
    else std::snprintf(command,sizeof command,"uvol %s %d",due->user,due->want_volume);
    b.send(command);due->next=frame_now+kUserResendFrames;
}
int find_person(const char* user){for(int i=0;i<ncrowd;i++)if(!std::strcmp(crowd[i].p.id,user))return i;return -1;}
int person_actions(const Caller& c){return c.p.live||c.p.cam?3:2;}

// The panel.
char timer_shown[16]="\x01"; // the timer's text now
// The timer's box is as wide as the widest text of its format ("8:88", "88:88", "8:88:88"),
// measured on a transparent probe once per format: right-aligned in it, the digits' right
// edge and the clock never move as the seconds change (proportional digits made them jump).
void* timer_probe=nullptr; int probe_wait=0; float timer_w=0;
void* dock=nullptr; void* dock_mid=nullptr; void* dock_end=nullptr; void* title=nullptr; void* clock=nullptr; void* timer=nullptr;
void* row_bg[kRows]={}; void* row_avatar[kRows]={}; void* row_ring[kRows]={}; void* row_name[kRows]={};
void* row_icon[kRows]={};
// Call media status: a LIVE / CAM badge under each name, the focused person's ring, the "Open
// Discord to watch" note, and (experimental, pref overlay_video) the person's still frame.
void* row_badge[kRows]={}; void* row_focus=nullptr; void* watch_note=nullptr; void* frame_img=nullptr;
constexpr std::uint64_t kWatchMs=4000;
std::uint64_t watch_until=0; char watch_user[24]=""; // engine ms: the note's end, and for whom
FramePoll fpoll; long long frame_shown=-1;          // the mtime last handed to frame_img
constexpr float kFrameW=480,kFrameH=270,kFrameX=kDockX-kFrameW-16; // 320x180 shown at 1.5x, left of the panel
void* tile[kTiles]={}; void* tile_icon[kTiles]={}; void* tile_label[kTiles]={}; void* tile_sub=nullptr;
void* tile_focus=nullptr; void* rule=nullptr;
void* hint_icon[4]={}; void* hint_text[4]={};
// The tabs, and Chat/Mentions: the four rows are shared (never both at once).
void* tabs_bg=nullptr; void* tab_on=nullptr; void* page_word[kPages]={}; void* tab_badge=nullptr; void* tab_count=nullptr;
void* head_icon=nullptr; void* head_title=nullptr; void* head_sub=nullptr;
struct MsgRow { void *bg,*avatar,*name,*time,*text,*chip,*loc; } mrow[kMsgRows]={};
void* men_focus=nullptr; void* in_field=nullptr; void* in_text=nullptr; void* in_kb=nullptr;
void* empty_text=nullptr;
int rows_layout=0; bool row_mine[kMsgRows]={}; bool row_dim[kMsgRows]={}; int strip_page=-1,title_mode=1; // row_dim: an offline friend's dimmed avatar (ovl35)
// A tab switch: the page's content is set at once but shown a frame later (PUI trims and lays
// text out lazily: a fast switch drew the new text in the old layout, past the panel), and the
// tab highlight slides over (ease-out, 8 frames).
int reveal=0;           // frames until the new page's content shows
float pill_x=-1,pill_from=0; int slide_t=99; // the highlight's x now, where the slide began, its frame
constexpr int kSlide=8;
// The talking card.
void* card=nullptr;
// LIVE pill: the lab's Tuned model, raster and layout. No sliced background art.
namespace pill=pill_lab;
void *live_background=nullptr,*live_icon=nullptr,*live_time=nullptr,*live_eye=nullptr,*live_count=nullptr,*live_mic=nullptr;
void *live_time_probes[10]{},*live_count_probes[10]{};
int live_time_len=0,live_count_len=0,live_probe_wait=0;
float live_time_w=0,live_count_w=0;
int live_cached_corner=-1;float live_cached_width=-1;
bool live_background_ready=false;
char live_image_path[200]{};
void* talk_avatar[kTalkRows]={}; void* talk_ring[kTalkRows]={}; void* talk_name[kTalkRows]={};
void* talk_bars[kTalkRows]={};
// The status strip (three widgets, top centre): while the panel is closed it shows the mic state
// while muted or deafened in a call, and for 5 s after the call or mic state changes (joined,
// left, muted, unmuted) or after the mute chord. Clock: the engine's ms (frames vary with load).
constexpr float kStatusW=320,kStatusH=50,kStatusX=960-kStatusW/2,kStatusY=22;
constexpr std::uint64_t kStatusMs=5000;
void* status_bg=nullptr; void* status_icon=nullptr; void* status_text=nullptr;
std::uint64_t status_until=0;  // engine ms; 0: only the persistent muted state
char status_note[72]="";       // the transient text
const char* status_art="mic";  // its icon
bool status_seen=false;        // a first core line arrived (the first one is not a change)
char last_call_state='-',last_me='o';
void* tab_pill[kTabCount]={}; void* tab_word[kTabCount]={}; void* chip_l1=nullptr; void* chip_r1=nullptr;
void* set_bg[kSettingRows]={}; void* set_name[kSettingRows]={}; void* set_value[kSettingRows]={};
void* set_chevron[kSettingRows]={}; void* set_toggle[kSettingRows]={};
void* slider_track[kSliders]={}; void* slider_fill[kSliders]={}; void* slider_knob[kSliders]={};
void* set_focus=nullptr; void* drop_bg=nullptr; void* drop_on=nullptr; void* drop_check=nullptr;
void* drop_word[kOptions]={};
void* nitro_note[2]={}; // under Quality's choices: above 720p · 30 fps is Nitro's

const char* const kCommands[kTiles]={"mute","deafen","golive","leave"};

// Copies the next field (up to stop) of *p into out and moves *p past it.
void field(const char** p,char* out,std::size_t cap,char stop='|'){
    const char* end=std::strchr(*p,stop);
    std::size_t n=end?std::size_t(end-*p):std::strlen(*p);
    std::snprintf(out,cap,"%.*s",int(n),*p);
    utf8_sanitize(out); // ovl35: a field cut by cap (or an old core's cut) never ends in half a character
    *p+=end?n+1:n;
}

void path(char* out,std::size_t cap,const char* dir,const char* name){std::snprintf(out,cap,"%s%s.png",dir,name);}

void* image(Builder& b,const Rect& r,const char* art){
    char p[160];path(p,sizeof p,kArt,art);
    return b.add_image(r,p);
}
void art(Builder& b,void* w,const char* name){char p[160];path(p,sizeof p,kArt,name);b.set_image(w,p);}

void* label(Builder& b,const Rect& r,float size,int weight,const Color& c,int align=0,const char* text=""){
    void* l=b.add_label(nullptr,r,text);
    if(l)b.set_text_style(l,size,weight,c,align);
    return l;
}

void show(Builder& b,void* w,bool on){if(w)b.set_visible(w,on);}

int hex_digit(char c){return c>='0'&&c<='9'?c-'0':c>='A'&&c<='F'?c-'A'+10:c>='a'&&c<='f'?c-'a'+10:-1;}
bool audio_name(const char* from,char* out,std::size_t cap){
    if(!cap)return false;
    std::size_t n=0;
    while(*from){
        unsigned char c=*from++;
        if(c=='%'){
            if(!from[0]||!from[1]||hex_digit(from[0])<0||hex_digit(from[1])<0)return false;
            c=unsigned(hex_digit(from[0])*16+hex_digit(from[1]));from+=2;}
        if(n+1>=cap)return false;
        out[n++]=c>=0x20?char(c):' ';
    }
    out[n]=0;
    // A line can end after a complete escape but in the middle of a UTF-8 character.
    for(std::size_t i=0;i<n;++i){
        unsigned c=static_cast<unsigned char>(out[i]);
        if(c<0x80)continue;
        const int extra=c>=0xc2&&c<=0xdf?1:c>=0xe0&&c<=0xef?2:c>=0xf0&&c<=0xf4?3:0;
        if(!extra||i+extra>=n)return false;
        unsigned point=c&((1u<<(6-extra))-1);
        for(int j=0;j<extra;++j){
            c=static_cast<unsigned char>(out[++i]);
            if((c&0xc0)!=0x80)return false;
            point=(point<<6)|(c&0x3f);
        }
        if(point<(extra==1?0x80u:extra==2?0x800u:0x10000u)||point>0x10ffff||
           (point>=0xd800&&point<=0xdfff))return false;
    }
    return n!=0;
}

// Strict decimal tokens: no scanf overflow, signs, suffixes or missing separators.
bool audio_number(const char*& p,const char* end,int max,char stop,int& value){
    value=0;
    const char* start=p;
    while(p<end&&*p>='0'&&*p<='9'){
        const int digit=*p++-'0';
        if(value>max/10||(value==max/10&&digit>max%10))return false;
        value=value*10+digit;
    }
    if(p==start)return false;
    if(stop)return p<end&&*p++==stop;
    return p==end;
}

void parse_audio(const char* text,State& s){
    const char* p=text;
    const char* end=std::strchr(p,';');if(!end)end=p+std::strlen(p);
    int vid,pid;
    if(!audio_number(p,end,65535,'.',vid))return;
    const char* split=static_cast<const char*>(std::memchr(p,'.',std::size_t(end-p)));
    if(!audio_number(p,split?split:end,65535,0,pid))return;
    s.audio_vid[1]=vid;s.audio_pid[1]=pid;
    if(split){
        p=split+1;
        if(!audio_number(p,end,65535,'.',vid)||!audio_number(p,end,65535,0,pid))return;
    }
    s.audio_vid[0]=vid;s.audio_pid[0]=pid;
    s.audio_wire=true;
    p=*end?end+1:end;
    while(*p){
        const char* part=p;
        end=std::strchr(p,';');if(!end)end=p+std::strlen(p);
        p=*end?end+1:end;
        const int dir=end-part>=3&&!std::strncmp(part,"in:",3)?0:end-part>=4&&!std::strncmp(part,"out:",4)?1:-1;
        if(dir<0)continue;
        const char* q=part+(dir?4:3);
        const char* colon=static_cast<const char*>(std::memchr(q,':',std::size_t(end-q)));
        if(!colon)continue;
        int selected;
        if(!audio_number(q,colon,2147483647,0,selected))selected=-1;
        q=colon+1;
        AudioList next;next.count=0;
        int index=0;
        while(q<end&&index<kOptions){
            const char* entry=q;
            const char* last=static_cast<const char*>(std::memchr(q,',',std::size_t(end-q)));
            if(!last)last=end;
            q=last<end?last+1:last;
            const int original=index++;
            AudioOption d;
            if(!audio_number(entry,last,5,'.',d.choice)||
               !audio_number(entry,last,65535,'.',d.vid)||!audio_number(entry,last,65535,'~',d.pid)||
               last-entry>=128)continue;
            char name[128];std::memcpy(name,entry,std::size_t(last-entry));name[last-entry]=0;
            if(!audio_name(name,d.name,sizeof d.name))continue;
            if(d.choice==0 && !std::strcmp(d.name,"Default"))d=AudioOption{}; // Legacy core.
            if(original==selected)next.selected=next.count;
            next.options[next.count++]=d;
        }
        if(next.count&&next.options[0].choice==0){
            s.audio[dir]=next;
        }
    }
}

}  // namespace

// Reads a core line into s; false when it is not one.
bool parse(const char* line,State& s){
    if(!line||std::strncmp(line,"3|",2))return false;
    s=State{};
    const char* p=line+2;
    char f[64];
    field(&p,f,sizeof f);s.state=f[0]?f[0]:'-';
    field(&p,f,sizeof f);s.me=f[0]?f[0]:'o';
    field(&p,f,sizeof f);s.glance=f[0]=='1';
    field(&p,s.live,sizeof s.live);
    field(&p,f,sizeof f);std::sscanf(f,"%d",&s.viewers);
    field(&p,s.call,sizeof s.call);
    field(&p,s.timer,sizeof s.timer);
    field(&p,s.quality,sizeof s.quality);
    char values[128];field(&p,values,sizeof values);
    const char* v=values;
    for(int i=0;i<kSettingCount&&*v;i++){char one[8];field(&v,one,sizeof one,'.');std::sscanf(one,"%d",&s.set[i]);}
    char bt[400];field(&p,bt,sizeof bt);
    const char* q=bt;
    field(&q,f,sizeof f,'~');s.bt_on=f[0]=='1'||f[0]=='2';s.airpods=f[0]=='2';
    field(&q,s.connected,sizeof s.connected,'~');
    while(*q&&s.devices<4){
        char one[64];field(&q,one,sizeof one,';');
        const char* d=one;
        field(&d,s.dev_addr[s.devices],sizeof s.dev_addr[0],'^');
        field(&d,s.dev_name[s.devices],sizeof s.dev_name[0],'^');
        ++s.devices;}
    char people[1600];field(&p,people,sizeof people);
    const char* members=people;
    while(*members&&s.count<8){
        char one[200];field(&members,one,sizeof one,',');
        const char* q=one;Person& who=s.people[s.count++];
        field(&q,who.id,sizeof who.id,'~');
        field(&q,who.avatar,sizeof who.avatar,'~');
        field(&q,who.name,sizeof who.name,'~');
        const MediaFlags f=decode_person_flags(q);
        who.flag=f.base;who.live=f.live;who.cam=f.cam;
    }
    s.talk_wire=std::strchr(p,'|')!=nullptr; // a field after audio (audio never holds a '|')
    char audio[1440];field(&p,audio,sizeof audio);
    parse_audio(audio,s);
    char talk[OVL_TALK_MAX*26];field(&p,talk,sizeof talk);
    s.ntalk=ovl_talk_decode(talk,s.talk,OVL_TALK_MAX);
    return true;
}

// Reads a chat feed into c; false (c untouched) when it is not one. Too-long fields are cut,
// records past the limits and unknown ones are skipped.
bool parse_chat(const char* feed,Chat& c){
    if(!feed||std::strncmp(feed,"H\t",2))return false;
    static Chat next; // 10 KB: off the stack
    next.n=next.nmen=0;next.kind='-';next.chan[0]=next.title[0]=next.sub[0]=next.icon[0]=next.focus[0]=0;next.unseen=0;
    bool header=false;
    const char* p=feed;
    while(*p){
        const char* nl=std::strchr(p,'\n');
        std::size_t len=nl?std::size_t(nl-p):std::strlen(p);
        char one[700];
        std::snprintf(one,sizeof one,"%.*s",int(len<sizeof one-1?len:sizeof one-1),p);
        p+=nl?len+1:len;
        if(len<2||one[1]!='\t')continue;
        const char* q=one+2;
        char f[32];
        if(one[0]=='H'&&!header){
            header=true;
            field(&q,f,sizeof f,'\t');next.kind=f[0]=='c'||f[0]=='d'?f[0]:'-';
            field(&q,next.chan,sizeof next.chan,'\t');
            field(&q,next.title,sizeof next.title,'\t');
            field(&q,next.sub,sizeof next.sub,'\t');
            field(&q,next.icon,sizeof next.icon,'\t');
            field(&q,f,sizeof f,'\t');if(std::sscanf(f,"%d",&next.unseen)!=1||next.unseen<0)next.unseen=0;
            field(&q,next.focus,sizeof next.focus,'\t');
        }else if(one[0]=='M'&&next.n<kMsgMax){
            Msg& m=next.msgs[next.n++];
            field(&q,m.id,sizeof m.id,'\t');field(&q,m.avatar,sizeof m.avatar,'\t');
            field(&q,m.name,sizeof m.name,'\t');field(&q,m.time,sizeof m.time,'\t');
            field(&q,f,sizeof f,'\t');m.mine=f[0]=='1';
            field(&q,m.text,sizeof m.text,'\t');
        }else if(one[0]=='N'&&next.nmen<kMenMax){
            Men& m=next.men[next.nmen++];
            field(&q,m.id,sizeof m.id,'\t');field(&q,m.chan,sizeof m.chan,'\t');
            field(&q,m.place,sizeof m.place,'\t');field(&q,m.avatar,sizeof m.avatar,'\t');
            field(&q,m.name,sizeof m.name,'\t');field(&q,m.age,sizeof m.age,'\t');
            field(&q,m.text,sizeof m.text,'\t');
        }
    }
    c=next;
    return true;
}

void set_page(int to,Builder& b); // ovl35: the Friends tab opens a chat (defined below, outside this namespace)
namespace {

// The panel is three slices (rounded top, a middle that stretches, rounded bottom), so it
// ends under whatever it holds: content_end is that, the rule and the hints follow it.
void place(Builder& b,float tiles_top,float content_end){
    const float ry=content_end+32,hy=ry+28,bottom=hy+70;
    b.set_rect(dock,{kDockX,kDockY,kDockW,40});
    b.set_rect(dock_mid,{kDockX,kDockY+40,kDockW,bottom-kDockY-80});
    b.set_rect(dock_end,{kDockX,bottom-40,kDockW,40});
    if(tiles_top>0){
        for(int i=0;i<kTiles;i++){
            const float x=kRowX+kTileStep*i;
            b.set_rect(tile[i],{x,tiles_top,kTileW,kTileH});
            b.set_rect(tile_icon[i],{x+38,tiles_top+(i==2?22:28),46,46});
            b.set_rect(tile_label[i],{x,tiles_top+(i==2?76:86),kTileW,30});}
        b.set_rect(tile_sub,{kRowX+kTileStep*2,tiles_top+104,kTileW,24});
        b.set_rect(tile_focus,{kRowX+kTileStep*focus-6,tiles_top-6,134,152});}
    b.set_rect(rule,{kRowX,ry,kRowW,2});
    // A label's text sits high in its box: 5 px lower lines it up with the 37 px glyphs.
    const Rect call_g[4]={{1347,hy+1,37,37},{1472,hy+1,37,37},{1600,hy+5,78,28},{0,0,1,1}};
    const Rect call_w[4]={{1392,hy+5,76,40},{1517,hy+5,66,40},{1686,hy+5,86,40},{0,0,1,1}};
    // Chat and Mentions (d-chat, e-mentions): the action, the tabs, then Close at the right.
    // With Square (back to the default chat) on Chat: Type, Call chat, Tabs, Close, closer together.
    const Rect back_g[4]={{1347,hy+1,37,37},{1745,hy+1,37,37},{1599,hy+5,82,28},{1450,hy+1,37,37}};
    const Rect back_w[4]={{1390,hy+5,50,40},{1788,hy+5,62,40},{1687,hy+5,48,40},{1493,hy+5,96,40}};
    const Rect list_g[4]={{1347,hy+1,37,37},{1722,hy+1,37,37},{1528,hy+5,82,28},{0,0,1,1}};
    const Rect list_w[4]={{1392,hy+5,90,40},{1767,hy+5,100,40},{1618,hy+5,70,40},{0,0,1,1}};
    const bool lists=!settings&&page>0,back=lists&&((page==1&&chat.focus[0])||page>=3); // Voice: Square cycles its lists; Activity: Profile
    for(int i=0;i<4;i++){
        b.set_rect(hint_icon[i],back?back_g[i]:lists?list_g[i]:call_g[i]);
        b.set_rect(hint_text[i],back?back_w[i]:lists?list_w[i]:call_w[i]);}
    if(settings){
        b.set_rect(hint_icon[2],{1600,hy+1,37,37});
        b.set_rect(hint_text[2],{1645,hy+5,86,40});
    }
}

void set_avatar(Builder& b,void* w,const Person& who){
    char p[160];
    if(who.avatar[0])path(p,sizeof p,kAvatars,who.avatar);
    else path(p,sizeof p,kArt,"avatar_none"); // until the core has fetched it
    b.set_image(w,p);
}

// The settings' choices for a row: names into out, how many, and the current one.
int choices(int s,const char* out[kOptions],int& current){
    int n=0;current=kOptions; // none checked
    if(s==kInput||s==kOutput){
        const AudioList& list=st.audio[s==kOutput];current=list.selected;
        for(int i=0;i<list.count;i++)out[n++]=list.options[i].name;
        return n;}
    if(s==kHeadset){
        for(int d=0;d<st.devices&&n<kOptions;d++){
            if(!std::strcmp(st.dev_addr[d],st.connected))current=n;
            out[n++]=st.dev_name[d];}
        if(st.connected[0]&&n<kOptions)out[n++]="Disconnect";
        return n;}
    const Setting& set=kSettings[s];
    for(int v=set.min;v<=set.max&&n<kOptions;v++)out[n++]=set.names[v];
    current=st.set[s]-set.min;
    return n;
}

void value_text(int s,char* out,std::size_t cap){
    if(s==kSetButtons){std::snprintf(out,cap,"Record");return;}
    if(s==kOpenMode&&st.set[s]){combo_text(st.set[kOpenCombo],out,cap);return;}
    if(s==kInput||s==kOutput){
        const AudioList& list=st.audio[s==kOutput];
        const char* name=list.options[list.selected].name;
        int n=int(std::strlen(name));
        // "Automatic (DAC)" closed shows the device itself; the open list keeps the full label.
        if(!std::strncmp(name,"Automatic (",11)&&n>12&&name[n-1]==')'){name+=11;n-=12;}
        const int full=n;
        if(n>18)n=18;
        while(n&&n<full&&(name[n]&0xc0)==0x80)--n;
        std::snprintf(out,cap,"%.*s%s",n,name,n<full?"...":"");return;}

    if(s==kBluetooth){std::snprintf(out,cap,"%s",st.bt_on?"On":"Off");return;}
    if(s==kHeadset){
        int d=-1;for(int i=0;i<st.devices;i++)if(!std::strcmp(st.dev_addr[i],st.connected))d=i;
        std::snprintf(out,cap,"%s",!st.bt_on?"Bluetooth off":!st.devices?"None paired":d<0?"Not connected":st.dev_name[d]);
        return;}
    const Setting& set=kSettings[s];const int v=st.set[s];
    if(s==0&&st.live[0])std::snprintf(out,cap,"Live now");
    else if(set.names)std::snprintf(out,cap,"%s",set.names[v<set.min?set.min:v>set.max?set.max:v]);
    else if(set.unit[0]=='s')std::snprintf(out,cap,"\xe2\x80\xb9  %d.%d s  \xe2\x80\xba",(v+3)/10,(v+3)%10);
    else std::snprintf(out,cap,"%d%s",v*set.scale,set.unit);
}

bool can_open(int s){ // a row whose choices open
    if(s==kHeadset)return st.devices&&st.bt_on;
    if(s==kBluetooth)return false;
    return kind_of(s)==Kind::choice&&!(s==0&&st.live[0]);
}

// Tab order is independent of the stable wire slots.
int rows_in(const Tab& t){return t.count;}
int setting_at(const Tab& t,int at){
    return t.rows[at>=0&&at<t.count?at:0];
}

// The highlighted Quality choice needs Nitro (or a boosted server): a note, shown when going
// up from 720p · 30 fps.
bool nitro_choice(){return expanded&&setting_at(kTabs[tab],row)==0&&option>0&&st.set[0]==0;}
// The highlighted Input/Output choice is only listed (choice 5): the PS5 has it, USB headset is Off, or
// the core still scans.
const AudioOption* held_choice(){
    const int s=setting_at(kTabs[tab],row);
    if(!expanded||(s!=kInput&&s!=kOutput))return nullptr;
    const AudioList& list=st.audio[s==kOutput];
    return option>=0&&option<list.count&&list.options[option].choice==5?&list.options[option]:nullptr;
}
constexpr float kNoteH=76;

int combo_lines(char (&lines)[8][64]){
    int line=0;
    if(recording){
        std::snprintf(lines[line++],64,"Hold 2 or more buttons for 2 seconds.");
        std::snprintf(lines[line++],64,"%s",(recorder.combo&~0xfffffu)?"These buttons cannot be saved.":"Holding Circle alone cancels.");
    }else if(combo_status[0])std::snprintf(lines[line++],64,"%s",combo_status);
    const auto mask=recording?recorder.combo:combo_save?std::uint32_t(recorded_combo):std::uint32_t(st.set[kOpenCombo]);
    char names[256];combo_text(mask,names,sizeof names);
    if(recording&&mask){char held[256];std::snprintf(held,sizeof held,"Holding: %s",names);std::snprintf(names,sizeof names,"%s",held);}
    // Wrap at spaces between button names; never shrink the couch-readable type.
    const char* word=names;
    while(*word&&line<8){
        std::size_t n=std::strlen(word);if(n>38){n=38;while(n&&word[n]!=' ')--n;if(!n)n=38;}
        std::snprintf(lines[line++],64,"%.*s",int(n),word);word+=n;while(*word==' ')++word;
    }
    return line;
}
const char* setting_help_id(int s){
    if(s==kInput)return "input";
    if(s==kOutput)return "output";
    if(s==kSetButtons)return "record_combo";
    if(s==kHeadset)return "bt_device";
    if(s==kBluetooth)return "bluetooth";
    return s>=0&&s<kSettingCount?kSettings[s].key:nullptr;
}
const SettingHelp* selected_help(){return setting_help_entry(setting_help_id(setting_at(kTabs[tab],row)));}

// Conservative glyph widths keep wrapping independent of PUI's delayed measurement.
// Break only between words; long words get a smaller font, never a partial word.
float help_width(const char* text,float size){
    float width=0;
    for(const unsigned char* p=reinterpret_cast<const unsigned char*>(text);*p;++p){
        if((*p&0xc0)==0x80)continue;
        width+=size*(*p==' '?0.3f:std::strchr("ilI.,:;'!|",*p)?0.35f:
                    std::strchr("mwMW@",*p)?1.0f:*p>=128?1.0f:0.7f);
    }
    return width;
}
int wrap_help(const char* text,char (*lines)[512],int limit,float size,float width){
    int n=0;
    if(!text||!limit)return 0;
    lines[0][0]=0;
    while(*text&&n<limit){
        if(*text=='\n'){++text;++n;if(n<limit)lines[n][0]=0;continue;}
        if(*text==' '){++text;continue;}
        const char* end=text;while(*end&&*end!=' '&&*end!='\n')++end;
        const int len=int(end-text);
        char candidate[512];
        std::snprintf(candidate,sizeof candidate,"%s%s%.*s",lines[n],lines[n][0]?" ":"",len,text);
        if(lines[n][0]&&help_width(candidate,size)>width){
            if(++n==limit)break;
            lines[n][0]=0;
        }
        const auto used=std::strlen(lines[n]);
        std::snprintf(lines[n]+used,512-used,"%s%.*s",used?" ":"",len,text);
        text=end;
    }
    return n<limit?n+(lines[n][0]?1:0):n;
}
int help_content(char (&lines)[20][512],int& titles){
    const SettingHelp* help=selected_help();titles=0;
    if(!help)return 0;
    titles=wrap_help(help->title,lines,4,28,kRowW-44);
    return titles+wrap_help(help->text,lines+titles,20-titles,23,kRowW-44);
}

// Every row keeps its full label/value, using two lines when needed.
void setting_label(Builder& b,void* widget,const char* text,float x,float y,float width,float size,int weight,int align){
    char lines[20][512]={};const int count=wrap_help(text,lines,20,size,width);
    char wrapped[1024]={};float widest=0;
    for(int i=0;i<count;i++){
        const auto n=std::strlen(wrapped);
        std::snprintf(wrapped+n,sizeof wrapped-n,"%s%s",i==1?"\n":i?" ":"",lines[i]);
    }
    const char* second=std::strchr(wrapped,'\n');
    if(second){char first[512];std::snprintf(first,sizeof first,"%.*s",int(second-wrapped),wrapped);
        widest=help_width(first,size);const float rest=help_width(second+1,size);if(rest>widest)widest=rest;
    }else widest=help_width(wrapped,size);
    if(widest>width)size*=width/widest;
    b.set_text(widget,wrapped);b.set_text_style(widget,size,weight,kText,align);
    b.set_rect(widget,{x,y+(count>1?5:15),width,count>1?52.0f:36.0f});
}
float end_of_combo_rows(){return kItemY+kItemStep*rows_in(kTabs[2])+12;}

// Where settings rows and their current content end.
float settings_end(){
    const Tab& t=kTabs[tab];
    if(settings_help){char lines[20][512]={};int titles=0;const int count=help_content(lines,titles);
        return kItemY+count*34+titles*6+24;}
    float end=kItemY+kItemStep*(rows_in(t)-1)+kItemH;
    if(expanded){const char* names[kOptions];int current=0;end+=20+kOptionH*choices(setting_at(t,row),names,current);}
    if(tab==2&&!expanded){
        char lines[8][64]={};const int n=combo_lines(lines);
        return (recording?kItemY:end_of_combo_rows())+n*32;
    }
    return end+(nitro_choice()||held_choice()?kNoteH:0);
}

void render_settings(Builder& b){
    const Tab& t=kTabs[tab];
    // The tabs: pills tinted coral for the open one, L1 and R1 at the ends.
    float x=kRowX;
    b.set_rect(chip_l1,{x,kTabY+7,38,26});x+=38+7;
    for(int i=0;i<kTabCount;i++){
        b.set_rect(tab_pill[i],{x,kTabY,kTabs[i].w,40});
        b.set_rect(tab_word[i],{x,kTabY+8,kTabs[i].w,32}); // PUI sets text high in its box
        b.set_tint(tab_pill[i],i==tab?kCoral:Color{0.235f,0.247f,0.275f,1});
        x+=kTabs[i].w+7;}
    b.set_rect(chip_r1,{x,kTabY+7,38,26});
    for(int i=0;i<kTabCount;i++){show(b,tab_pill[i],settings);show(b,tab_word[i],settings);}
    show(b,chip_l1,settings);show(b,chip_r1,settings);

    // The rows, the open one's choices under it pushing the rest down.
    const char* names[kOptions];int current=0,count=0;
    if(expanded)count=choices(setting_at(t,row),names,current);
    const float drop_h=expanded?12+kOptionH*count+8:0;
    int slider=0;
    for(int i=0;i<kSettingRows;i++){
        const bool used=settings&&!settings_help&&!recording&&i<rows_in(t);
        const int s=used?setting_at(t,i):0;
        const float y=kItemY+kItemStep*i+(expanded&&i>row?drop_h:0);
        char text[512];
        if(used){
            b.set_rect(set_bg[i],{kRowX,y,kRowW,kItemH});
            const char* name=s==kInput?"Input":s==kOutput?"Output":s==kHeadset?"Bluetooth headset":s==kBluetooth?"Bluetooth":s==kSetButtons?"Record button combo":kSettings[s].title;
            setting_label(b,set_name[i],name,kRowX+22,y,kind_of(s)==Kind::slider?220:246,22,3,0);
            value_text(s,text,sizeof text);
            setting_label(b,set_value[i],text,kRowX+276,y,kRowW-(can_open(s)?338:298),21,0,2);
            b.set_rect(set_chevron[i],{kRowX+kRowW-50,y+19,24,24});
            art(b,set_chevron[i],expanded&&i==row?"chevron_up":"chevron_down");
            b.set_rect(set_toggle[i],{kRowX+kRowW-82,y+14,60,34});}
        const bool toggle=used&&kind_of(s)==Kind::toggle;
        if(toggle)art(b,set_toggle[i],(s==kBluetooth?st.bt_on:st.set[s])?"toggle_on":"toggle_off");
        show(b,set_bg[i],used);show(b,set_name[i],used);show(b,set_value[i],used&&!toggle);
        show(b,set_chevron[i],used&&can_open(s));show(b,set_toggle[i],toggle);
        if(used&&s>=0&&kind_of(s)==Kind::slider&&slider<kSliders){
            const Setting& set=kSettings[s];
            const float frac=float(st.set[s]-set.min)/float(set.max-set.min),tx=kRowX+250;
            b.set_rect(slider_track[slider],{tx,y+27,170,8});
            b.set_rect(slider_fill[slider],{tx,y+27,170*frac<8?8:170*frac,8});
            b.set_rect(slider_knob[slider],{tx+170*frac-13,y+18,26,26});
            b.set_rect(set_value[i],{kRowX+430,y+15,67,36});
            ++slider;}
    }
    for(int i=0;i<kSliders;i++){show(b,slider_track[i],settings&&i<slider);show(b,slider_fill[i],settings&&i<slider);
        show(b,slider_knob[i],settings&&i<slider);}
    b.set_rect(set_focus,{kRowX,kItemY+kItemStep*row,kRowW,kItemH});
    show(b,set_focus,settings&&!settings_help&&!recording&&rows_in(t));

    // The inline choices.
    const float dy=kItemY+kItemStep*row+kItemH+6;
    if(expanded){
        char bg[16];std::snprintf(bg,sizeof bg,"dropdown_%d",count<2?2:count);
        art(b,drop_bg,bg);
        b.set_rect(drop_bg,{kRowX+20,dy,kRowW-20,12+kOptionH*count});
        b.set_rect(drop_on,{kRowX+28,dy+6+kOptionH*option,kRowW-36,44});
        b.set_rect(drop_check,{kRowX+kRowW-48,dy+6+kOptionH*current+10,24,24});
        for(int j=0;j<count;j++){
            b.set_rect(drop_word[j],{kRowX+48,dy+6+kOptionH*j+6,kRowW-120,34});
            b.set_text(drop_word[j],names[j]);}}
    show(b,drop_bg,settings&&expanded);show(b,drop_on,settings&&expanded);
    show(b,drop_check,settings&&expanded&&current<count);
    for(int j=0;j<kOptions;j++)show(b,drop_word[j],settings&&expanded&&j<count);
    const AudioOption* held=settings?held_choice():nullptr;
    const bool note=settings&&(nitro_choice()||held);
    if(note){
        const float ny=dy+12+kOptionH*count+12;
        b.set_rect(nitro_note[0],{kRowX+22,ny,kRowW-44,30});
        b.set_rect(nitro_note[1],{kRowX+22,ny+32,kRowW-44,30});
        const bool off=held&&!std::strncmp(held->name,"USB Off",7),scan=held&&!std::strncmp(held->name,"Scanning",8);
        b.set_text(nitro_note[0],!held?"Needs Nitro or a boosted server":off?"USB headset is Off in Dcord":
                   scan?"Looking for USB audio devices":"The PS5 controls this headset");
        b.set_text(nitro_note[1],!held?"Without them it may lag or fail for viewers":off?"Turn it on in Settings, Headsets":
                   scan?"This takes about two seconds":"Change it in PS5 Settings > Sound");
        b.set_text_style(nitro_note[1],19,0,kDim,0);}
    show(b,nitro_note[0],note);show(b,nitro_note[1],note);
    char lines[8][64]={};
    const int line=combo_lines(lines);
    for(int i=0;i<8;i++){
        const bool shown=settings&&!settings_help&&tab==2&&!expanded&&i<line;
        b.set_text_style(combo_note[i],23,0,kDim,0);
        show(b,combo_note[i],shown);
        if(shown){b.set_text(combo_note[i],lines[i]);
            b.set_rect(combo_note[i],{kRowX+22,(recording?kItemY: end_of_combo_rows())+i*32,kRowW-44,32});}}

    if(settings&&settings_help){
        char lines[20][512]={};int titles=0;const int count=help_content(lines,titles);
        float y=kItemY;
        for(int i=0;i<count;i++){
            void* w=i<8?combo_note[i]:i<14?set_name[i-8]:set_value[i-14];
            const float size=i<titles?28:23,width=help_width(lines[i],size);
            b.set_text(w,lines[i]);
            b.set_text_style(w,width>kRowW-44?size*(kRowW-44)/width:size,i<titles?3:0,i<titles?kWhite:kText,0);
            b.set_rect(w,{kRowX+22,y,kRowW-44,40});show(b,w,true);
            y+=i<titles?40:34;
            if(i+1==titles)y+=16;
        }
    }

}

// The keyboard. Geometry and tables go with overlay/tools/overlay_art.py (KB_*, LOWER, SYMBOLS).
constexpr float kKbX=60,kKbY=630,kKbW=1232,kKbH=394,kKbPad=26,kKbCol=108,kKbRow=70,kKbKey=62;
constexpr float kKbFieldY=546,kKbFieldH=72;
constexpr int kKbCols=11,kKbMax=2000; // characters: Discord's limit
enum class Fn{shift,page,space,back,left,right,send};
struct FuncKey { float x,w; Fn fn; };
constexpr FuncKey kFuncs[]={{0,1.5f,Fn::shift},{1.5f,1.5f,Fn::page},{3,3,Fn::space},{6,1.5f,Fn::back},
                            {7.5f,1,Fn::left},{8.5f,1,Fn::right},{9.5f,1.5f,Fn::send}};
constexpr int kFuncCount=int(sizeof kFuncs/sizeof *kFuncs);
constexpr const char* kLower[4]={"1234567890@","qwertyuiop#","asdfghjkl'/","zxcvbnm,.?!"};
constexpr const char* kSymbols[3][kKbCols]={
    {"!","\"","#","$","%","&","'","(",")","*","+"},
    {"-","/",":",";","<","=",">","[","]","\\","^"},
    {"_","`","{","|","}","~",",",".","?","\xe2\x82\xac","\xc2\xa3"}};
void* kb_field=nullptr; void* kb_input=nullptr; void* kb_pages=nullptr; void* kb_hl=nullptr;
void* kb_measure=nullptr; // an inkless copy of the text before the caret: its width places the caret
void* kb_bar=nullptr;     // the caret: a thin coral bar over the text (a "|" in it moved the letters)
int kb_blink=0;           // frames since the last key: the caret blinks once it rests
int kb_hold=0;            // frames the stick has stayed in one direction (it repeats)
char kb_shown[kKbMax*4+16]=""; int kb_style=-1; // what the field's label has now (skip unchanged)
bool kb=false;
char kb_channel[24]=""; // where the text goes: Chat's channel (set when it opens)
char kb_title[72]="";   // its name for the placeholder ("#raid-night", a DM's person)
char kb_text[kKbMax*4+1]="";
int kb_len=0,kb_chars=0,kb_caret=0; // bytes, characters, the caret's byte offset
int kb_shift=0;  // 0 off, 1 the next letter, 2 caps lock
int kb_page=0;   // 0 letters, 1 symbols
int kb_row=1,kb_col=0; // the highlighted key (row 4: an index into kFuncs)
float kb_x=0.5f; // the column it was last moved to along a row: up and down keep it
int kb_sx=0,kb_sy=0; // the stick's last direction

int key_count(int row){return row<4?kKbCols:kFuncCount;}
float key_left(int row,int i){return row<4?float(i):kFuncs[i].x;}
float key_width(int row,int i){return row<4?1.0f:kFuncs[i].w;}
float key_center(int row,int i){return key_left(row,i)+key_width(row,i)/2;}
// The key of a row nearest (by its middle) to x.
int key_near(int row,float x){
    int best=0;float gap=1e9f;
    for(int i=0;i<key_count(row);i++){
        const float d=key_center(row,i)>x?key_center(row,i)-x:x-key_center(row,i);
        if(d<gap-0.001f){gap=d;best=i;}}
    return best;
}
// What a character key types now (UTF-8, row 0 to 3).
const char* key_text(int row,int col,char* one){
    if(kb_page&&row>0)return kSymbols[row-1][col];
    one[0]=kLower[row][col];one[1]=0;
    if(kb_shift&&one[0]>='a'&&one[0]<='z')one[0]=char(one[0]-32);
    return one;
}

constexpr float kKbTextX=kKbX+28,kKbTextSize=30;
// The text as the field shows it: the part around the caret (an estimate of the text's width
// stands in for measuring; PUI cuts what is too long at its end, which would hide the caret).
float char_em(unsigned cp){
    if(cp>=0x2e80)return 1.0f;
    if(cp>=0x80)return 0.7f;
    if(cp=='m'||cp=='w'||cp=='M'||cp=='W'||cp=='@')return 0.95f;
    if(std::strchr("iljtf'.,:;!|I()[] `",int(cp)))return 0.34f;
    return cp>='A'&&cp<='Z'?0.72f:0.62f;
}
unsigned cp_at(const char* s,int at,int* len){
    const unsigned char c=static_cast<unsigned char>(s[at]);
    int n=c<0x80?1:c<0xe0?2:c<0xf0?3:4;
    unsigned cp=n==1?c:n==2?c&0x1f:n==3?c&0x0f:c&0x07;
    for(int i=1;i<n;i++){if((static_cast<unsigned char>(s[at+i])&0xc0)!=0x80){n=i;break;}cp=cp<<6|(static_cast<unsigned char>(s[at+i])&0x3f);}
    *len=n;return cp;
}
int cp_before(const char* s,int at){int p=at-1;while(p>0&&(static_cast<unsigned char>(s[p])&0xc0)==0x80)p--;return p;}
void field_text(char* out,std::size_t cap,int* caret_at){
    constexpr float kSize=30,kBudget=1020; // px of text the box holds (less the caret and the ellipses)
    float used=0;
    int a=kb_caret,z=kb_caret;
    auto right=[&](float room){ // grows the window rightwards by room px
        while(z<kb_len){int n;const float w=char_em(cp_at(kb_text,z,&n))*kSize;if(used+w>room)break;used+=w;z+=n;}};
    right(kBudget*0.25f);
    while(a>0){const int p=cp_before(kb_text,a);int n;const float w=char_em(cp_at(kb_text,p,&n))*kSize;
        if(used+w>kBudget)break;used+=w;a=p;}
    right(kBudget);
    int at=0;
    auto put=[&](const char* s,int n){if(at+n<int(cap)){std::memcpy(out+at,s,std::size_t(n));at+=n;}};
    if(a>0)put("\xe2\x80\xa6",3);
    put(kb_text+a,kb_caret-a);*caret_at=at;put(kb_text+kb_caret,z-kb_caret);
    if(z<kb_len)put("\xe2\x80\xa6",3);
    out[at]=0;
}

// Only the highlight (a move): the cheap path, every repeat of a held button.
void place_hl(Builder& b){
    const float w=key_width(kb_row,kb_col);
    art(b,kb_hl,w>2?"kb_hl_3":w>1?"kb_hl_15":"kb_hl_1");
    b.set_rect(kb_hl,{kKbX+kKbPad+kKbCol*key_left(kb_row,kb_col),kKbY+kKbPad+kKbRow*kb_row,kKbCol*w-8,kKbKey});
}
void render_kb(Builder& b){
    const bool on=kb&&open;
    show(b,kb_field,on);show(b,kb_input,on);show(b,kb_pages,on);show(b,kb_hl,on);show(b,kb_bar,on);
    show(b,kb_measure,on); // inkless; drawn only so PUI lays it out
    if(!on)return;
    static char text[kKbMax*4+16]; // off the stack
    int caret_at=0;
    if(kb_len)field_text(text,sizeof text,&caret_at);
    else if(kb_channel[0])std::snprintf(text,sizeof text,"Message %s",chat.title);
    else if(kb_title[0])std::snprintf(text,sizeof text,"Message %s",kb_title);
    else std::snprintf(text,sizeof text,"Message");
    if(kb_style!=(kb_len?1:0)){kb_style=kb_len?1:0;b.set_text_style(kb_input,kKbTextSize,3,kb_len?kWhite:kDim,0);}
    if(std::strcmp(text,kb_shown)){std::snprintf(kb_shown,sizeof kb_shown,"%s",text);b.set_text(kb_input,text);}
    // The caret: after the text before it, as PUI measures it (an estimate when it cannot).
    char before[kKbMax*4+16];std::snprintf(before,sizeof before,"%.*s",caret_at,text);
    float x=0;
    if(caret_at){
        b.set_text(kb_measure,before);x=b.text_width(kb_measure);
        if(x<=0){x=0;for(int i=0;i<caret_at;){int n;x+=char_em(cp_at(before,i,&n))*kKbTextSize;i+=n;}}}
    else b.set_text(kb_measure,""); // nothing stale under the placeholder
    b.set_rect(kb_bar,{kKbTextX+x,kKbFieldY+16,3,40});
    art(b,kb_pages,kb_page?"kb_symbols":kb_shift==2?"kb_caps":kb_shift?"kb_upper":"kb_lower");
    place_hl(b);
}

// The tabs, Chat and Mentions. The panel's top: the tab strip; under it Chat's header and four
// messages and the input row, or Mentions' four rows (the same row widgets).
constexpr float kStripY=46,kSegW=kRowW/kPages,kStripH=64,kTabOnW=kSegW-6; // kPages segments over the 519 px strip
constexpr float kTitleY=118,kTitleH=44; // the call page's title line, under the tab strip (the timer shares it)
constexpr float kHeadY=124,kChatY=208,kChatH=126,kChatStep=136,kInputY=kChatY+kChatStep*kMsgRows+2,kInputH=72;
constexpr float kMenY=124,kMenH=172,kMenStep=182;
const char* const kPageNames[kPages]={"Call","Chat","Mentions","Voice","Activity","Friends"};
// ovl35: five or six tabs share the 519 px strip: a smaller word, and Mentions' word moves further left
// for its unread badge (the badge sits at the end of its narrower segment).
constexpr int kTabFont=kPages<=4?21:kPages==5?19:17;
constexpr float kBadgeShift=kPages<=4?14:16;

// "Night Shift \xc2\xb7 #raid-night" splits into the server and the channel; a DM has no
// separator.
void split_place(const char* place,char* server,std::size_t scap,char* chan,std::size_t ccap){
    const char* dot=std::strstr(place," \xc2\xb7 ");
    if(!dot){server[0]=chan[0]=0;return;}
    std::snprintf(server,scap,"%.*s",int(dot-place),place);
    std::snprintf(chan,ccap,"%s",dot+4);
}

bool loading(){return pend_chan[0]&&std::strcmp(chat.chan,pend_chan)!=0&&frame_now<pend_until;}
bool chat_ready(){return chat.kind!='-'&&!loading();}
int max_scroll(){return chat.n>kMsgRows?chat.n-kMsgRows:0;}
int men_shown(){return chat.nmen<kMsgRows?chat.nmen:kMsgRows;}

void set_key_avatar(Builder& b,void* w,const char* key){
    char p[160];
    if(key[0])path(p,sizeof p,kAvatars,key);
    else path(p,sizeof p,kArt,"avatar_none"); // until the core has fetched it
    b.set_image(w,p);
}

float pill_target(){return kRowX+3+kSegW*page;}
void render_tabs(Builder& b,bool on){
    show(b,tabs_bg,on);show(b,tab_on,on);
    for(void* w:page_word)show(b,w,on);
    const bool badge=on&&chat.unseen>0&&page!=2;
    show(b,tab_badge,badge);show(b,tab_count,badge);
    if(!on)return;
    b.set_rect(tabs_bg,{kRowX,kStripY,kRowW,kStripH});
    if(slide_t>=kSlide){pill_x=pill_target();b.set_rect(tab_on,{pill_x,kStripY+4,kTabOnW,56});} // else on_tick slides it
    for(int i=0;i<kPages;i++)
        b.set_rect(page_word[i],{kRowX+kSegW*i-(i==2&&badge?kBadgeShift:0),kStripY+15,kSegW,36});
    if(strip_page!=page){
        strip_page=page;
        for(int i=0;i<kPages;i++)b.set_text_style(page_word[i],kTabFont,3,i==page?kWhite:kDim,1);}
    if(badge){
        const Rect r{kRowX+kSegW*3-34,kStripY+17,30,30}; // at the end of Mentions' segment
        char n[8];std::snprintf(n,sizeof n,chat.unseen>9?"9+":"%d",chat.unseen);
        b.set_rect(tab_badge,r);b.set_rect(tab_count,r);b.set_text(tab_count,n);}
}

// ovl37 (Friend Activity, the profile card): a row of three lines - the name, then two lines of 21 px
// text (text and loc), each made smaller (down to 14 px) until it fits. Overlay labels draw one line
// each (worker style_label: MaxLineCount 1), so a second line is a second label. line_size caches each
// label's size so the console's font is only rebuilt when it changes.
constexpr float kLineW=kRowW-112-20,kLineWide=kRowW-48,kLineBig=21,kLineSmall=14; // 14: as the tiles' subtitle
float line_size[kMsgRows][2]={};
bool row_wide[kMsgRows]={}; // the profile card's Server and Channel rows: lines from the row's left edge, no icon
void line_rects(Builder& b,int row,bool wide){
    if(row_wide[row]==wide)return;
    row_wide[row]=wide;
    const float y=kChatY+kChatStep*row,x=wide?kRowX+24:kRowX+112,width=wide?kLineWide:kLineW;
    b.set_rect(mrow[row].text,{x,y+50,width,34});b.set_rect(mrow[row].loc,{x,y+86,width,34});
}
float glyph_w(unsigned char c,float size){
    return size*(c==' '?0.3f:std::strchr("ilI.,:;'!|",c)?0.35f:std::strchr("mwMW@",c)?1.0f:c>=128?1.0f:0.7f);}
// text into two lines of at most width px at the returned size: whole words while they fit, a word
// longer than a line is broken between characters. At the smallest size whatever is left goes on the
// second line (the label trims it; the profile card has the rest).
float split_two(const char* text,float width,char* l1,char* l2,std::size_t cap){
    const float sizes[]={kLineBig,19,17,15,kLineSmall};
    for(float size:sizes){
        const unsigned char* p=reinterpret_cast<const unsigned char*>(text?text:"");
        std::size_t n=std::strlen(reinterpret_cast<const char*>(p)),cut=n,space=0;float w=0;
        for(std::size_t i=0;i<n;){
            std::size_t len=1;while(i+len<n&&(p[i+len]&0xc0)==0x80)++len;
            w+=glyph_w(p[i],size);
            if(w>width){cut=space?space:i;break;}
            if(p[i]==' ')space=i;
            i+=len;}
        std::size_t rest=cut;while(rest<n&&p[rest]==' ')++rest;
        const char* tail=reinterpret_cast<const char*>(p)+rest;
        if(cut==0&&n){cut=n;rest=n;tail="";} // nothing fits (cannot happen with real widths): one line
        std::snprintf(l1,cap,"%.*s",int(cut<cap?cut:cap-1),reinterpret_cast<const char*>(p));
        std::snprintf(l2,cap,"%s",tail);
        if(help_width(l2,size)<=width||size==kLineSmall)return size;
    }
    return kLineSmall;
}
void set_line(Builder& b,int row,int which,const char* text,float size,const Color& ink){
    MsgRow& r=mrow[row];void* w=which?r.loc:r.text;
    if(line_size[row][which]!=size){line_size[row][which]=size;b.set_text_style(w,size,0,ink,0);}
    b.set_text(w,text);
}
// A row's two lines: one text over both (split_two), or two texts each fitted on its own line.
void row_lines(Builder& b,int row,const char* first,const char* second){
    if(!second){
        char l1[512],l2[512];const float size=split_two(first,row_wide[row]?kLineWide:kLineW,l1,l2,sizeof l1);
        set_line(b,row,0,l1,size,kText);set_line(b,row,1,l2,size,kText);return;}
    float s1=help_width(first,kLineBig),s2=help_width(second,kLineBig);
    s1=s1>kLineW?kLineBig*kLineW/s1:kLineBig;s2=s2>kLineW?kLineBig*kLineW/s2:kLineBig;
    set_line(b,row,0,first,s1<kLineSmall?kLineSmall:float(int(s1)),kText);
    set_line(b,row,1,second,s2<kLineSmall?kLineSmall:float(int(s2)),kDim);
}

void layout_rows(Builder& b,int layout){
    if(rows_layout==layout)return;
    const bool was3=rows_layout==3;
    rows_layout=layout;
    for(int i=0;i<kMsgRows;i++){
        MsgRow& r=mrow[i];row_mine[i]=false;
        if(was3&&layout!=3){ // the three-line rows' own sizes go
            b.set_text_style(r.text,24,0,kText,0);b.set_text_style(r.loc,19,0,kDim,0);
            line_size[i][0]=line_size[i][1]=0;}
        row_wide[i]=false;
        if(layout==3){
            const float y=kChatY+kChatStep*i;
            b.set_rect(r.bg,{kRowX,y,kRowW,kChatH});
            b.set_rect(r.avatar,{kRowX+16,y+23,80,80});
            b.set_rect(r.name,{kRowX+112,y+6,240,40});
            b.set_rect(r.time,{kRowX+kRowW-20-130,y+10,130,36});
            b.set_rect(r.text,{kRowX+112,y+50,kLineW,34});
            b.set_rect(r.loc,{kRowX+112,y+86,kLineW,34});
        }else if(layout==1){
            const float y=kChatY+kChatStep*i;
            b.set_rect(r.bg,{kRowX,y,kRowW,kChatH});
            b.set_rect(r.avatar,{kRowX+16,y+23,80,80});
            b.set_rect(r.name,{kRowX+112,y+14,240,40});
            b.set_rect(r.time,{kRowX+kRowW-20-130,y+14,130,40});
            b.set_rect(r.text,{kRowX+112,y+66,kRowW-112-20,44});
            b.set_rect(r.chip,{kRowX+112,y+73,62,30});
        }else{
            const float y=kMenY+kMenStep*i;
            b.set_rect(r.bg,{kRowX,y,kRowW,kMenH});
            b.set_rect(r.loc,{kRowX+24,y+14,kRowW-24-110-20,30});
            b.set_rect(r.time,{kRowX+kRowW-20-90,y+14,90,30});
            b.set_rect(r.avatar,{kRowX+24,y+58,56,56});
            b.set_rect(r.name,{kRowX+96,y+58,250,56});
            b.set_rect(r.text,{kRowX+24,y+122,kRowW-48,38});
        }}
}

// The Voice tab (lists.bin): how many rows the list shown has, a row's id (its selection is kept by it).
// Channels: the tree's rows (vrows); a person's row has its channel's id (vsel_member tells them apart).
int vcount(int mode=-1){if(mode<0)mode=vmode;return mode==0?nvrows:vlists.ng;}
const char* vid(int mode,int i){return mode==0?vlists.v[vrows[i].ch].id:vlists.g[i].id;}
const char* vrow_member(int i){return vrows[i].mem>=0?vlists.m[vrows[i].mem].user:"";}
bool channel_open(const char* id){
    for(int i=0;i<nvexp;i++)if(!std::strcmp(vexp[i],id))return true;
    return false;
}
void set_channel_open(const char* id,bool on){
    int at=-1;
    for(int i=0;i<nvexp;i++)if(!std::strcmp(vexp[i],id))at=i;
    if(on==(at>=0)||!id[0]||std::strlen(id)>=sizeof vexp[0])return;
    if(!on){for(int i=at;i+1<nvexp;i++)std::memcpy(vexp[i],vexp[i+1],sizeof vexp[0]);--nvexp;return;}
    if(nvexp==kExpandMax){for(int i=0;i+1<nvexp;i++)std::memcpy(vexp[i],vexp[i+1],sizeof vexp[0]);--nvexp;} // the oldest closes
    std::snprintf(vexp[nvexp++],sizeof vexp[0],"%s",id);
}
// The rows of the Channels tree from vlists and the expanded set.
void build_vrows(){
    nvrows=0;
    for(int c=0;c<vlists.nv;c++){
        vrows[nvrows++]={c,-1};
        if(!channel_open(vlists.v[c].id))continue;
        for(int m=0;m<vlists.nm;m++)
            if(!std::strcmp(vlists.m[m].channel,vlists.v[c].id))vrows[nvrows++]={c,m};
    }
}
// The Channels row of a channel (and a person in it, "" for the channel's own row); -1 when gone.
int find_vrow(const char* chan,const char* member){
    for(int i=0;i<nvrows;i++)
        if(!std::strcmp(vid(0,i),chan)&&!std::strcmp(vrow_member(i),member))return i;
    return -1;
}
void remember_vsel(int i){
    if(i<0||i>=nvrows)return;
    std::snprintf(vsel_id[0],sizeof vsel_id[0],"%s",vid(0,i));
    std::snprintf(vsel_member,sizeof vsel_member,"%s",vrow_member(i));
}
// Each server's last selected channel, so coming back to it lands where the user was.
void remember_server_pick(){
    if(!vlists.guild[0]||!vsel_id[0][0])return;
    int at=kServerMemory-1;
    for(int i=0;i<kServerMemory;i++)if(!std::strcmp(vpicks[i].guild,vlists.guild)){at=i;break;}
    for(int i=at;i>0;i--)vpicks[i]=vpicks[i-1];
    std::snprintf(vpicks[0].guild,sizeof vpicks[0].guild,"%s",vlists.guild);
    std::snprintf(vpicks[0].chan,sizeof vpicks[0].chan,"%s",vsel_id[0]);
}
const char* server_pick(const char* guild){
    for(const ServerPick& p:vpicks)if(p.guild[0]&&!std::strcmp(p.guild,guild))return p.chan;
    return "";
}
const char* guild_name(const char* id){
    for(int i=0;i<vlists.ng;i++)if(!std::strcmp(vlists.g[i].id,id))return vlists.g[i].name;
    return "";
}
// Nothing from the core yet, or the server asked for is not in the feed yet.
bool voice_loading(){return !lists_ok||(gpend[0]&&std::strcmp(vlists.guild,gpend)!=0&&frame_now<gpend_until);}
// The selection in the list, and the four-row window around it.
void voice_clamp(){
    const int n=vcount();int& sel=vsel[vmode];int& top=vtop[vmode];
    if(sel>=n)sel=n>0?n-1:0;
    if(sel<0)sel=0;
    const int last_top=n>kMsgRows?n-kMsgRows:0;
    if(top>last_top)top=last_top;
    if(sel<top)top=sel;
    if(sel>=top+kMsgRows)top=sel-kMsgRows+1;
    if(top<0)top=0;
}
// The header: the server (or the list's name) and what is going on (a join, a failure).
void voice_head(Builder& b,bool wait){
    char title[96],sub[120];
    const char* status=vlists.status;
    if(vmode==0){
        const char* name=guild_name(wait&&gpend[0]?gpend:vlists.guild);
        std::snprintf(title,sizeof title,"%s",name[0]?name:"Voice channels");
    }else std::snprintf(title,sizeof title,"%s","Servers");
    if(!wait&&!std::strncmp(status,"error:",6))std::snprintf(sub,sizeof sub,"Couldn't join: %s",status+6);
    else if(!wait&&(vpend[0]||!std::strcmp(status,"joining")))std::snprintf(sub,sizeof sub,"Joining\xe2\x80\xa6");
    else if(vmode==0){ // where the cursor is (a list of 20+), and what Triangle does
        if(!vlists.nv)std::snprintf(sub,sizeof sub,"Voice channels");
        else{
            const int at=nvrows?vrows[vsel[0]<nvrows?vsel[0]:nvrows-1].ch:0;
            // ovl37: a server with more voice channels than the feed carries says so (never a silent cut).
            if(vlists.voice_total>vlists.nv)std::snprintf(sub,sizeof sub,"%d of %d \xc2\xb7 first %d of %d listed",at+1,vlists.nv,vlists.nv,vlists.voice_total);
            else std::snprintf(sub,sizeof sub,"%d of %d \xc2\xb7 Triangle: who is in",at+1,vlists.nv);}}
    else std::snprintf(sub,sizeof sub,"Cross shows a server's channels");
    b.set_text(head_title,title);b.set_text(head_sub,sub);
    art(b,head_icon,vmode==1?"hash_icon":"headphones");
    b.set_rect(head_icon,{kRowX+6,kHeadY,64,64});
    const float room=kRowW-88;
    b.set_rect(head_title,{kRowX+88,kHeadY-2,room,38});
    b.set_rect(head_sub,{kRowX+88,kHeadY+36,room,28});
}
// The list's rows (Chat's geometry), the one we are in (or the server shown) on the coral row, the
// cursor (Mentions' focus frame) on the selection. Returns how many show.
int voice_rows(Builder& b){
    voice_clamp();
    const int n=vcount(),top=vtop[vmode],count=n-top<kMsgRows?n-top:kMsgRows;
    for(int i=0;i<count;i++){
        const int at=top+i;MsgRow& r=mrow[i];
        if(row_mine[i]){row_mine[i]=false;b.set_rect(r.text,{kRowX+112,kChatY+kChatStep*i+66,kRowW-112-20,44});}
        char when[32]="",text[96]="";const char* name="";bool mark=false;
        if(vmode==0&&vrows[at].mem>=0){ // a person in an expanded channel
            const ovl_member& m=vlists.m[vrows[at].mem];const ovl_channel& c=vlists.v[vrows[at].ch];name=m.name;
            const MediaFlags f=decode_person_flags(m.flags);
            std::snprintf(when,sizeof when,"%s",f.live?"LIVE":f.cam?"CAM":f.base=='d'?"Deafened":f.base=='m'?"Muted":"");
            std::snprintf(text,sizeof text,"in %s",c.name);
            mark=vlists.current[0]&&!std::strcmp(c.id,vlists.current);
            set_key_avatar(b,r.avatar,"");
        }else if(vmode==0){
            const ovl_channel& c=vlists.v[vrows[at].ch];name=c.name;
            mark=vlists.current[0]&&!std::strcmp(c.id,vlists.current);
            // The count always shows (an empty channel says 0), so a 20-channel list reads at a glance.
            if(mark)std::snprintf(when,sizeof when,"In call");
            else if(vpend[0]&&!std::strcmp(c.id,vpend))std::snprintf(when,sizeof when,"Joining\xe2\x80\xa6");
            else if(c.limit)std::snprintf(when,sizeof when,"%d/%d",c.users,c.limit);
            else std::snprintf(when,sizeof when,"%d",c.users);
            if(!c.users)std::snprintf(text,sizeof text,"Empty \xc2\xb7 Cross joins");
            else if(channel_open(c.id))std::snprintf(text,sizeof text,c.users==1?"1 person below":"%d people below",c.users);
            else std::snprintf(text,sizeof text,"%s",c.who);
            art(b,r.avatar,"headphones");
        }else{
            const ovl_guild& g=vlists.g[at];name=g.name;
            mark=!std::strcmp(g.id,vlists.guild);
            if(mark)std::snprintf(when,sizeof when,"Shown");
            if(g.in_voice)std::snprintf(text,sizeof text,"%d in voice",g.in_voice);
            else std::snprintf(text,sizeof text,"No one in voice");
            art(b,r.avatar,"hash_icon");
        }
        art(b,r.bg,mark?"msg_row_me":"msg_row");
        b.set_text(r.name,name);b.set_text(r.time,when);b.set_text(r.text,text);
    }
    b.set_rect(men_focus,{kRowX,kChatY+kChatStep*(vsel[vmode]-top),kRowW,kChatH});
    return count;
}

// ---- ovl35: Friend Activity (page 4) and a friend's profile card ------------------------------------
void render(Builder& b);
const ovl_person* roster_of(const char* user){
    for(int i=0;i<vlists.np;i++)if(!std::strcmp(vlists.p[i].user,user))return &vlists.p[i];
    return nullptr;
}
const ovl_friend* voice_of(const char* user){
    for(int i=0;i<vlists.nf;i++)if(!std::strcmp(vlists.f[i].user,user))return &vlists.f[i];
    return nullptr;
}
const char* status_word(char s){return s=='o'?"Online":s=='i'?"Idle":s=='d'?"Do Not Disturb":"Offline";}
bool has_flag(const ovl_person* p,char f){return p&&std::strchr(p->flags,f)!=nullptr;}
// A friend in voice can be joined: a channel this account sees, or a DM call; not the one we are in.
bool joinable(const ovl_friend& f){return f.kind!='h'&&f.channel[0]&&!(vlists.current[0]&&!std::strcmp(f.channel,vlists.current));}
// The selection and the four-row window around it, for a list of n.
void list_window(int n,int& sel,int& top){
    if(sel>=n)sel=n>0?n-1:0;
    if(sel<0)sel=0;
    const int last_top=n>kMsgRows?n-kMsgRows:0;
    if(top>last_top)top=last_top;
    if(sel<top)top=sel;
    if(sel>=top+kMsgRows)top=sel-kMsgRows+1;
    if(top<0)top=0;
}
void list_head(Builder& b,const char* title,const char* sub,const char* icon,const char* avatar_key=nullptr){
    b.set_text(head_title,title);b.set_text(head_sub,sub);
    if(avatar_key)set_key_avatar(b,head_icon,avatar_key);else art(b,head_icon,icon);
    b.set_rect(head_icon,{kRowX+6,kHeadY,64,64});
    const float room=kRowW-88;
    b.set_rect(head_title,{kRowX+88,kHeadY-2,room,38});
    b.set_rect(head_sub,{kRowX+88,kHeadY+36,room,28});
}
// ovl37: where a friend in voice is, as two lines: the server and the channel (a DM call: its name and
// "Direct call"; a channel this account cannot see: the server, if known, and "Private voice channel").
void friend_place(const ovl_friend& f,char* server,std::size_t scap,char* chan,std::size_t ccap){
    if(f.kind=='d'){std::snprintf(server,scap,"%s",f.where[0]?f.where:"Direct call");std::snprintf(chan,ccap,"Direct call");return;}
    if(f.kind=='h'){std::snprintf(server,scap,"%s",f.server[0]?f.server:"In a voice channel");std::snprintf(chan,ccap,"Private voice channel");return;}
    if(f.server[0]||f.chan_name[0]){std::snprintf(server,scap,"%s",f.server);std::snprintf(chan,ccap,"%s",f.chan_name);return;}
    split_place(f.where,server,scap,chan,ccap); // an older core: "Server · Channel" only
    if(!server[0]&&!chan[0]){std::snprintf(server,scap,"%s",f.where);}
}
void activity_head(Builder& b){
    char sub[120];
    const char* status=vlists.status;
    if(!std::strncmp(status,"error:",6))std::snprintf(sub,sizeof sub,"Couldn't join: %s",status+6);
    else if(vpend[0]||!std::strcmp(status,"joining"))std::snprintf(sub,sizeof sub,"Joining\xe2\x80\xa6");
    else std::snprintf(sub,sizeof sub,vlists.nf==1?"1 friend in voice \xc2\xb7 Triangle: profile":"%d friends in voice \xc2\xb7 Triangle: profile",vlists.nf);
    list_head(b,"Friend Activity",sub,"headphones");
}
// Each friend in voice: where (server and channel, a DM call, or "In a voice channel" when this
// account cannot see it), the coral row when it is our call.
int activity_rows(Builder& b){
    list_window(vlists.nf,asel,atop);
    const int n=vlists.nf,count=n-atop<kMsgRows?n-atop:kMsgRows;
    for(int i=0;i<count;i++){
        const ovl_friend& f=vlists.f[atop+i];MsgRow& r=mrow[i];
        if(row_mine[i]){row_mine[i]=false;b.set_rect(r.text,{kRowX+112,kChatY+kChatStep*i+66,kRowW-112-20,44});}
        const bool mark=vlists.current[0]&&f.channel[0]&&!std::strcmp(f.channel,vlists.current);
        const char* when=mark?"In call":vpend[0]&&f.channel[0]&&!std::strcmp(f.channel,vpend)?"Joining\xe2\x80\xa6":
                         f.kind=='d'?"DM call":f.kind=='h'?"Private":"";
        art(b,r.bg,mark?"msg_row_me":"msg_row");
        set_key_avatar(b,r.avatar,f.avatar);
        b.set_text(r.name,f.name);b.set_text(r.time,when);line_rects(b,i,false);
        char server[208],chan[208];friend_place(f,server,sizeof server,chan,sizeof chan);
        // ovl37: the server and the channel each on their own line; when one of them cannot fit a line
        // even at the smallest size, "Server · Channel" flows over both lines (the card has it all).
        if(help_width(server,kLineSmall)<=kLineW&&help_width(chan,kLineSmall)<=kLineW)row_lines(b,i,server,chan);
        else{char both[424];std::snprintf(both,sizeof both,"%s%s%s",server,chan[0]?" \xc2\xb7 ":"",chan);row_lines(b,i,both,nullptr);}
    }
    b.set_rect(men_focus,{kRowX,kChatY+kChatStep*(asel-atop),kRowW,kChatH});
    return count;
}
// The profile card: who (status, custom status), what they are doing, where they are in voice.
constexpr int kProfileRows=4; // ovl37: Status, Activity, then Server and Channel (or Voice: not in voice)
void profile_head(Builder& b){
    const ovl_person* p=roster_of(prof);const ovl_friend* v=voice_of(prof);
    const char* name=p?p->name:v?v->name:"Friend";
    char sub[120];
    std::snprintf(sub,sizeof sub,"%s \xc2\xb7 Circle: back",p?status_word(p->status):v?"In voice":"Friend");
    list_head(b,name,sub,"avatar_none",p&&p->avatar[0]?p->avatar:v&&v->avatar[0]?v->avatar:"");
}
int profile_rows(Builder& b){
    const ovl_person* p=roster_of(prof);const ovl_friend* v=voice_of(prof);
    const int rows=v?kProfileRows:kProfileRows-1;
    char server[208]="",chan[208]="";
    if(v)friend_place(*v,server,sizeof server,chan,sizeof chan);
    for(int i=0;i<rows;i++){
        MsgRow& r=mrow[i];
        art(b,r.bg,"msg_row");
        const char* name="";const char* when="";char text[208]="";
        if(i==0){
            name="Status";when=p?status_word(p->status):"";
            std::snprintf(text,sizeof text,"%s",p&&p->custom[0]?p->custom:p&&p->status!='f'?"No custom status":"Offline");
            if(p&&p->avatar[0])set_key_avatar(b,r.avatar,p->avatar);else set_key_avatar(b,r.avatar,v?v->avatar:"");
        }else if(i==1){
            name="Activity";
            std::snprintf(text,sizeof text,"%s",p&&p->activity[0]?p->activity:"Nothing right now");
            art(b,r.avatar,"golive");
        }else if(!v){
            name="Voice";std::snprintf(text,sizeof text,"Not in voice");
            art(b,r.avatar,"headphones");
        }else if(i==2){
            name=v->kind=='d'?"Call":"Server";std::snprintf(text,sizeof text,"%s",server);
            art(b,r.avatar,"hash_icon");
        }else{
            name=v->kind=='d'?"Where":"Channel";std::snprintf(text,sizeof text,"%s",chan);
            when=joinable(*v)?"Triangle joins":vlists.current[0]&&!std::strcmp(v->channel,vlists.current)?"In call":"";
            art(b,r.avatar,"headphones");
        }
        b.set_text(r.name,name);b.set_text(r.time,when);
        line_rects(b,i,v&&i>=2); // the server's and the channel's names get the row's full width
        row_lines(b,i,text,nullptr); // ovl37: the whole text over two lines
    }
    return rows;
}
// Join a friend's channel (the Activity row, or the profile's Voice row).
void join_friend(const ovl_friend& f,Builder& b){
    if(!joinable(f)||voice_loading())return;
    char command[64];
    if(std::snprintf(command,sizeof command,"join %s %s",f.kind=='d'||!f.guild[0]?"0":f.guild,f.channel)>=48)return; // cmd.bin holds 47
    b.send(command);
    std::snprintf(vpend,sizeof vpend,"%s",f.channel);vpend_until=frame_now+kJoinFrames;
    render(b);
}
void open_profile(const char* user,Builder& b){std::snprintf(prof,sizeof prof,"%s",user);render(b);}
// ovl35, item 4: chat with a friend (the Chat tab shows their DM once the core has it) or call them.
void friend_note(const char* text){std::snprintf(fnote,sizeof fnote,"%s",text);fnote_until=frame_now+60*5;}
void message_friend(const char* user,Builder& b){
    char command[64];
    if(std::snprintf(command,sizeof command,"dm %s",user)>=48)return; // cmd.bin holds 47
    b.send(command);
    const ovl_person* p=roster_of(user);const ovl_friend* v=voice_of(user);
    // The Chat tab waits for that DM (its channel when known; a new one comes in a moment).
    std::snprintf(pend_chan,sizeof pend_chan,"%s",p&&p->dm[0]?p->dm:"new");
    std::snprintf(pend_title,sizeof pend_title,"%s",p?p->name:v?v->name:"Friend");
    std::snprintf(pend_sub,sizeof pend_sub,"Direct message");
    pend_until=frame_now+kPendFrames;
    scroll=0;last_focus[0]=0;
    set_page(1,b);
}
void call_friend(const char* user,Builder& b){
    char command[64];
    if(std::snprintf(command,sizeof command,"call %s",user)>=48)return; // cmd.bin holds 47
    b.send(command);
    const ovl_person* p=roster_of(user);
    char note[72];
    std::snprintf(note,sizeof note,has_flag(p,'c')?"Joining the call with %s\xe2\x80\xa6":"Calling %s\xe2\x80\xa6",p?p->name:"them");
    friend_note(note);
    if(p&&p->dm[0]){std::snprintf(vpend,sizeof vpend,"%s",p->dm);vpend_until=frame_now+kJoinFrames;}
    render(b);
}
// The profile card, from either tab: Cross opens the chat, Square calls, Triangle joins their voice channel.
void profile_pad(std::uint32_t down,Builder& b){
    const ovl_friend* v=voice_of(prof);
    if(down&kCross){message_friend(prof,b);return;}
    if(down&kSquare){call_friend(prof,b);return;}
    if((down&kTriangle)&&v)join_friend(*v,b);
}
void activity_pad(std::uint32_t down,Builder& b){
    if(prof[0]){profile_pad(down,b);return;}
    const int n=vlists.nf;
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0)+((down&kR2)?kMsgRows:0)-((down&kL2)?kMsgRows:0);
    if(move&&n){
        const int to=asel+move<0?0:asel+move>=n?n-1:asel+move;
        if(to!=asel){asel=to;std::snprintf(asel_id,sizeof asel_id,"%s",vlists.f[asel].user);render(b);}}
    if(!n||asel>=n)return;
    if(down&kTriangle){open_profile(vlists.f[asel].user,b);return;}
    if(down&kCross)join_friend(vlists.f[asel],b);
}

// ---- ovl35: the Friends tab (page 5) -----------------------------------------------------------------
int online_friends(){int n=0;for(int i=0;i<vlists.np;i++)n+=vlists.p[i].status!='f';return n;}
void friends_head(Builder& b){
    char sub[120];
    const int total=vlists.friends>vlists.np?vlists.friends:vlists.np;
    if(fnote_until&&frame_now<fnote_until)std::snprintf(sub,sizeof sub,"%s",fnote);
    else if(!std::strncmp(vlists.status,"error:",6))std::snprintf(sub,sizeof sub,"Couldn't join: %s",vlists.status+6);
    else if(total>vlists.np)std::snprintf(sub,sizeof sub,"%d online \xc2\xb7 first %d of %d",online_friends(),vlists.np,total);
    else std::snprintf(sub,sizeof sub,"%d online of %d \xc2\xb7 Triangle: profile",online_friends(),total);
    list_head(b,"Friends",sub,"avatar_none");
}
// Each friend: the avatar (dimmed when offline), the status on the right (Offline on every offline
// row, so the two halves of the list read apart), and what they are doing or that a call is going on.
int friends_rows(Builder& b){
    list_window(vlists.np,fsel,ftop);
    const int n=vlists.np,count=n-ftop<kMsgRows?n-ftop:kMsgRows;
    for(int i=0;i<count;i++){
        const ovl_person& p=vlists.p[ftop+i];MsgRow& r=mrow[i];
        if(row_mine[i]){row_mine[i]=false;b.set_rect(r.text,{kRowX+112,kChatY+kChatStep*i+66,kRowW-112-20,44});}
        const bool off=p.status=='f',call=has_flag(&p,'c');
        const char* when=call?"Call":p.status=='o'?"Online":p.status=='i'?"Idle":p.status=='d'?"Busy":"Offline";
        char text[140];
        if(call)std::snprintf(text,sizeof text,"Call going on \xc2\xb7 Square joins");
        else if(p.custom[0])std::snprintf(text,sizeof text,"%s",p.custom);
        else if(p.activity[0])std::snprintf(text,sizeof text,"%s",p.activity);
        else std::snprintf(text,sizeof text,"%s",off?"Offline":has_flag(&p,'v')?"In voice":status_word(p.status));
        art(b,r.bg,call?"msg_row_me":"msg_row");
        set_key_avatar(b,r.avatar,p.avatar);
        if(row_dim[i]!=off){row_dim[i]=off;b.set_tint(r.avatar,off?kDim:kWhite);}
        b.set_text(r.name,p.name);b.set_text(r.time,when);b.set_text(r.text,text);
    }
    b.set_rect(men_focus,{kRowX,kChatY+kChatStep*(fsel-ftop),kRowW,kChatH});
    return count;
}
void friends_pad(std::uint32_t down,Builder& b){
    if(prof[0]){profile_pad(down,b);return;}
    const int n=vlists.np;
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0)+((down&kR2)?kMsgRows:0)-((down&kL2)?kMsgRows:0);
    if(move&&n){
        const int to=fsel+move<0?0:fsel+move>=n?n-1:fsel+move;
        if(to!=fsel){fsel=to;std::snprintf(fsel_id,sizeof fsel_id,"%s",vlists.p[fsel].user);render(b);}}
    if(!n||fsel>=n)return;
    if(down&kTriangle){open_profile(vlists.p[fsel].user,b);return;}
    if(down&kCross){message_friend(vlists.p[fsel].user,b);return;}
    if(down&kSquare)call_friend(vlists.p[fsel].user,b);
}

// The rows' texts and pictures for the open tab; returns where the panel's content ends (0: neither tab).
float render_pages(Builder& b){
    const bool shown=open&&!settings;
    render_tabs(b,shown);
    const bool chat_on=shown&&page==1,men_on=shown&&page==2,wait=chat_on&&loading();
    const bool rows_chat=chat_on&&!wait&&chat.kind!='-'&&chat.n>0;
    const bool rows_men=men_on&&chat.nmen>0;
    const bool voice_on=shown&&page==3,vwait=voice_on&&voice_loading();
    const bool rows_voice=voice_on&&!vwait&&vcount()>0;
    // ovl35: Activity (the friends in voice) and Friends (every friend), or one friend's profile card.
    const bool fr_page=page==kFriendsPage;
    const bool act_on=shown&&(page==kActivityPage||fr_page),await_=act_on&&!lists_ok,card=act_on&&prof[0];
    const bool rows_act=act_on&&!await_&&(card||(fr_page?vlists.np:vlists.nf)>0);
    const bool dim_rows=rows_act&&!card&&fr_page; // only the Friends rows dim an avatar
    for(int i=0;i<kMsgRows;i++)if(row_dim[i]&&!dim_rows){row_dim[i]=false;b.set_tint(mrow[i].avatar,kWhite);}
    float end=0;
    // Chat's (and Voice's, Activity's) header, Chat's input row.
    const bool head=chat_on||voice_on||act_on;
    show(b,head_icon,head);show(b,head_title,head);show(b,head_sub,head);
    const bool input=chat_on&&chat_ready();
    show(b,in_field,input);show(b,in_text,input);show(b,in_kb,input);
    if(chat_on){
        if(wait){ // the mention's own place until the chat arrives
            b.set_text(head_title,pend_title);b.set_text(head_sub,pend_sub);
            art(b,head_icon,"hash_icon");
        }else if(chat.kind=='-'){
            b.set_text(head_title,"No chat");b.set_text(head_sub,"Open one in Dcord");
            art(b,head_icon,"hash_icon");
        }else{
            b.set_text(head_title,chat.title);b.set_text(head_sub,chat.sub);
            if(chat.kind=='d'&&chat.icon[0])set_key_avatar(b,head_icon,chat.icon);
            else art(b,head_icon,"hash_icon");
        }
        b.set_rect(head_icon,{kRowX+6,kHeadY,64,64});
        const float room=kRowW-88;
        b.set_rect(head_title,{kRowX+88,kHeadY-2,room,38});
        b.set_rect(head_sub,{kRowX+88,kHeadY+36,room,28});
        b.set_rect(in_field,{kRowX,kInputY,kRowW,kInputH});
        b.set_rect(in_text,{kRowX+24,kInputY+19,kRowW-24-76,48}); // PUI sets text high in its box
        b.set_rect(in_kb,{kRowX+kRowW-24-40,kInputY+21,40,30});
        char hint[100];std::snprintf(hint,sizeof hint,"Message %s",chat.title);
        b.set_text(in_text,hint);
        end=chat.kind=='-'&&!wait?kHeadY+64+40:kInputY+kInputH;
    }
    if(voice_on)voice_head(b,vwait);
    if(act_on){if(card)profile_head(b);else if(fr_page)friends_head(b);else activity_head(b);}
    // The shared rows.
    int shown_rows=0;
    const bool three=rows_act&&(card||!fr_page); // ovl37: Activity rows and the profile card: three lines
    if(rows_chat||rows_men||rows_voice||rows_act)layout_rows(b,rows_men?2:three?3:1); // Voice, Friends: Chat's geometry
    if(rows_chat){
        const int first=chat.n-kMsgRows-scroll>0?chat.n-kMsgRows-scroll:0;
        shown_rows=chat.n-first<kMsgRows?chat.n-first:kMsgRows;
        for(int i=0;i<shown_rows;i++){
            const Msg& m=chat.msgs[first+i];MsgRow& r=mrow[i];
            art(b,r.bg,m.mine?"msg_row_me":"msg_row");
            set_key_avatar(b,r.avatar,m.avatar);
            b.set_text(r.name,m.name);b.set_text(r.time,m.time);b.set_text(r.text,m.text);
            if(row_mine[i]!=m.mine){row_mine[i]=m.mine;
                b.set_rect(r.text,{kRowX+112+(m.mine?72:0),kChatY+kChatStep*i+66,kRowW-112-20-(m.mine?72:0),44});}
        }
    }else if(rows_men){
        if(men_sel>=chat.nmen)men_sel=chat.nmen-1;
        if(men_sel<men_top)men_top=men_sel;
        if(men_sel>=men_top+kMsgRows)men_top=men_sel-kMsgRows+1;
        shown_rows=men_shown();
        for(int i=0;i<shown_rows;i++){
            const Men& m=chat.men[men_top+i];MsgRow& r=mrow[i];
            art(b,r.bg,"men_row");
            set_key_avatar(b,r.avatar,m.avatar);
            b.set_text(r.loc,m.place);b.set_text(r.time,m.age);b.set_text(r.name,m.name);b.set_text(r.text,m.text);
        }
        const int at=men_sel-men_top;
        b.set_rect(men_focus,{kRowX,kMenY+kMenStep*at,kRowW,kMenH});
        end=kMenY+kMenStep*(shown_rows-1)+kMenH;
    }else if(rows_voice){
        shown_rows=voice_rows(b);
        end=kChatY+kChatStep*(shown_rows-1)+kChatH;
    }else if(rows_act){
        shown_rows=card?profile_rows(b):fr_page?friends_rows(b):activity_rows(b);
        end=kChatY+kChatStep*(shown_rows-1)+kChatH;
    }
    for(int i=0;i<kMsgRows;i++){
        MsgRow& r=mrow[i];
        const bool on=i<shown_rows&&(rows_chat||rows_men||rows_voice||rows_act);
        show(b,r.bg,on);show(b,r.avatar,on&&!(three&&row_wide[i]));show(b,r.name,on);show(b,r.time,on);show(b,r.text,on);
        show(b,r.chip,on&&rows_chat&&row_mine[i]);show(b,r.loc,on&&(rows_men||three));
    }
    show(b,men_focus,rows_men||rows_voice||(rows_act&&!card)); // the Voice and Activity tabs' cursor too
    // The empty states.
    const char* none=wait||vwait||await_?"Loading\xe2\x80\xa6":(chat_on&&chat.kind!='-'&&!chat.n)?"No messages yet":(men_on&&!chat.nmen)?"No mentions":
                     voice_on&&!rows_voice?(vmode==0?"No voice channels":"No servers"):act_on&&!rows_act?(fr_page?"No friends yet":"No friends in voice"):nullptr;
    show(b,empty_text,none!=nullptr);
    if(none){
        b.set_text(empty_text,none);
        const float y=chat_on||voice_on||act_on?kChatY+kChatStep*1:kMenY+20;
        b.set_rect(empty_text,{kRowX,y,kRowW,44});}
    if(men_on&&!chat.nmen)end=kMenY+110;
    if((voice_on&&!rows_voice)||(act_on&&!rows_act))end=kChatY+kChatStep+44+30;
    if(reveal){ // the new page is laid out (and the panel sized for it); it shows next frame
        void* const heads[]={head_icon,head_title,head_sub,in_field,in_text,in_kb,men_focus,empty_text};
        for(void* w:heads)show(b,w,false);
        for(MsgRow& r:mrow){void* const parts[]={r.bg,r.avatar,r.name,r.time,r.text,r.chip,r.loc};for(void* w:parts)show(b,w,false);}}
    return end;
}

// The timer's box ends at the cards' edge; the clock sits before it, centred on the digits.
void place_timer(Builder& b){
    // A right-aligned label keeps ~7 px after its text (the same photo): the box ends past the cards' edge by that.
    const float w=timer_w+8,right=kRowX+kRowW+7;
    // Measured on the console (a straight-on photo, the 132 px card as the ruler): at +2 the
    // digits' baseline was 10 px above the title's, the clock's middle 12 px below the digits'.
    b.set_rect(timer,{right-w,kTitleY+12,w,kTitleH});
    b.set_rect(clock,{right-w-34,kTitleY+16,26,26});
}

// ponytail: files from older builds are not swept (one ~80 KB PNG per corner/width per build);
// a sweep needs opendir/readdir/unlink, which no worker has run in ShellUI yet.
bool live_raster(const pill::Layout& layout,Builder& b){
    if(!live_background)return false;
#ifndef LIVE_PILL_HOST
    (void)mkdir("/user/data/dcord",0700);
    (void)mkdir("/user/data/dcord/overlay",0700);
#endif
    (void)mkdir(LIVE_PILL_DIR,0700);
    struct stat directory{};
    if(stat(LIVE_PILL_DIR,&directory)!=0||!S_ISDIR(directory.st_mode))return false;
    char next[200],temp[208];
    // Half-pixel units preserve the exact layout width in a bounded integer key.
    const int n=std::snprintf(next,sizeof next,"%s/%016llx_%d_%d.png",LIVE_PILL_DIR,
        (unsigned long long)OVERLAY_BUILD,layout.corner,int(layout.background.w*2));
    if(n<0||std::size_t(n)>=sizeof next)return false;
    struct stat info{};
    if(stat(next,&info)!=0){
        const int t=std::snprintf(temp,sizeof temp,"%s.tmp",next);
        if(t<0||std::size_t(t)>=sizeof temp)return false;
        // Reject a pre-existing temp symlink/non-regular entry before opening it.
        if(stat(temp,&info)==0&&!S_ISREG(info.st_mode))return false;
        FILE* f=std::fopen(temp,"wb");if(!f)return false;
        bool ok=pill::png(f,pill::shape(layout.background.w,layout.divider_x,layout.corner));
        if(std::fflush(f)!=0)ok=false;
        if(std::fclose(f)!=0)ok=false;
        if(ok)ok=std::rename(temp,next)==0;
        if(!ok){std::remove(temp);return false;}
    }else if(!S_ISREG(info.st_mode)||info.st_size<=0)return false;
    if(!b.set_image(live_background,next))return false;
    std::snprintf(live_image_path,sizeof live_image_path,"%s",next);return true;
}
Color pill_color(pill::Id r,pill::Id g,pill::Id b,pill::Id a){
    const auto c=pill::ink(r,g,b,a);return {c.r,c.g,c.b,c.a};
}
void place_live(Builder& b){
    const auto layout=pill::layout(st.set[kPillCorner],pill::get(pill::InsetX),pill::get(pill::InsetY),live_time_w,live_count_w);
    if(layout.corner!=live_cached_corner||layout.background.w!=live_cached_width){
        live_cached_corner=layout.corner;live_cached_width=layout.background.w;
        live_background_ready=live_raster(layout,b);
    }
    // Raster failure must not hide native labels/icons or display an old-corner shape.
    show(b,live_background,live_background_ready);
    if(live_background)b.set_rect(live_background,layout.background);
    if(live_icon)b.set_rect(live_icon,layout.live);
    b.set_rect(live_time,layout.time);
    if(live_eye)b.set_rect(live_eye,layout.eye);
    b.set_rect(live_count,layout.count);
    if(live_mic)b.set_rect(live_mic,layout.mic);
}

// The call page's focus: the tiles (0..kTiles-1), or a person of the call, any of them (ovl37: kTiles +
// their index in crowd; before, only the people with a stream or a camera in the four rows shown).
int focused_row(){
    if(focus<kTiles)return -1;
    const int i=focus-kTiles;
    return i<ncrowd?i:-1;
}
const char* focused_person_user(){const int r=focused_row();return r>=0?crowd[r].p.id:nullptr;}
const char* focused_media_user(){const int r=focused_row();return r>=0&&(crowd[r].p.live||crowd[r].p.cam)?crowd[r].p.id:nullptr;}
// The four-row window keeps the focused person inside it, and never shows past the last person.
void person_window(){
    const int r=focused_row();
    if(r>=0){if(r<ptop)ptop=r;if(r>=ptop+kRows)ptop=r-kRows+1;}
    const int last_top=ncrowd>kRows?ncrowd-kRows:0;
    if(ptop>last_top)ptop=last_top;
    if(ptop<0)ptop=0;
}
// After a new line or list: the focus goes back onto the same person wherever their row is now (ovl35).
// The core keeps the call's order stable, so this only matters when someone joins or leaves above them.
// They left: the person now in their place (the list closes up), or the tiles when nobody is left.
void refocus_person(const char* user,int was){
    for(int i=0;i<ncrowd;i++)if(!std::strcmp(crowd[i].p.id,user)){focus=kTiles+i;person_window();return;}
    if(focus>=kTiles)focus=ncrowd?kTiles+(was<ncrowd?was:ncrowd-1):tile_last;
    person_window();
}
// Up and Down on the call page (ovl37): through the people, and below the last one to the tiles. From
// the tiles, Up goes to the bottom row shown. by: rows (L2/R2: a page of four).
bool move_person(int by){
    if(focus<kTiles){
        if(by>0||!ncrowd)return false;
        tile_last=focus;
        const int bottom=(ptop+kRows<ncrowd?ptop+kRows:ncrowd)-1;
        const int to=bottom+by+1;
        focus=kTiles+(to<0?0:to);person_window();return true;}
    int to=focus-kTiles+by;
    if(to>=ncrowd&&by>1&&focus-kTiles<ncrowd-1)to=ncrowd-1; // a page down stops on the last person
    else if(to>=ncrowd){focus=tile_last;return true;}     // below the last person: the tiles
    if(to<0)to=0;
    if(to==focus-kTiles)return false;
    focus=kTiles+to;person_window();return true;
}
// The note under a person's name: LIVE / CAM, and this console's own playback of them.
void person_note(const Caller& c,char* out,std::size_t cap){
    const char* media=media_badge(c.p);
    char mine[24]="";
    if(c.muted_me)std::snprintf(mine,sizeof mine,"Muted for you");
    else if(c.volume!=100)std::snprintf(mine,sizeof mine,"Volume %d%%",c.volume);
    std::snprintf(out,cap,"%s%s%s",media,media[0]&&mine[0]?" \xc2\xb7 ":"",mine);
}
bool overlay_video_on(){return st.set[kOverlayVideo]==1;}

// "Watch in app": nothing plays here. A short note in the row, and an overlay.log line.
void render(Builder& b);
void watch_in_app(int r,Builder& b){
    const Person& p=crowd[r].p;
    std::snprintf(watch_user,sizeof watch_user,"%s",p.id);
    watch_until=b.now_ms()+kWatchMs;if(!watch_until)watch_until=1;
    char line[160];
    std::snprintf(line,sizeof line,"WATCH in app: user=%s live=%d cam=%d overlay_video=%d (hint shown, nothing played)",
                  p.id,p.live?1:0,p.cam?1:0,overlay_video_on()?1:0);
    b.log(line);
    render(b);
}

// The status strip: shown while the panel is closed, in a call muted or deafened (persistent), or
// for 5 s after a change (status_flash). Hidden with the panel open and when the core is gone.
void render_status(Builder& b){
    const bool in_call=st.state=='c'||st.state=='j';
    const bool muted=in_call&&(st.me=='m'||st.me=='d');
    const std::uint64_t now=b.now_ms();
    if(status_until&&now>=status_until)status_until=0;
    const bool note=status_until!=0;
    const bool on=!open&&st.state!='x'&&(note||muted);
    if(on){
        const char* icon=note?status_art:st.me=='d'?"headphones_off":"mic_off";
        const bool bad=!std::strcmp(icon,"mic_off")||!std::strcmp(icon,"headphones_off")||!std::strcmp(icon,"leave");
        art(b,status_icon,icon);
        b.set_tint(status_icon,bad?kLeaveInk:kOnline);
        b.set_text(status_text,note?status_note:st.me=='d'?"Deafened":"Muted");}
    show(b,status_bg,on);show(b,status_icon,on);show(b,status_text,on);
}
void status_flash(Builder& b,const char* text,const char* icon){
    std::snprintf(status_note,sizeof status_note,"%s",text);status_art=icon;
    status_until=b.now_ms()+kStatusMs;if(!status_until)status_until=1;
}
const char* mic_word(char me){return me=='d'?"Deafened":me=='m'?"Muted":"Mic on";}
const char* mic_art(char me){return me=='d'?"headphones_off":me=='m'?"mic_off":"mic";}

// A person's actions, on the mini settings' widgets (render_settings has hidden them: settings is off).
void render_person(Builder& b,const Caller& c){
    const int n=person_actions(c);
    const bool noting=watch_until&&b.now_ms()<watch_until&&!std::strcmp(watch_user,c.p.id);
    if(prow>=n)prow=n-1;
    for(int i=0;i<kSettingRows;i++){
        const bool used=i<n;
        const float y=kItemY+kItemStep*i;
        if(used){
            b.set_rect(set_bg[i],{kRowX,y,kRowW,kItemH});
            setting_label(b,set_name[i],i==0?"Mute for me":i==1?"Volume":"Watch in app",kRowX+22,y,i==1?220:246,22,3,0);}
        show(b,set_bg[i],used);show(b,set_name[i],used);show(b,set_chevron[i],false);
        show(b,set_toggle[i],used&&i==0);show(b,set_value[i],used&&i>0);
    }
    art(b,set_toggle[0],c.muted_me?"toggle_on":"toggle_off");
    b.set_rect(set_toggle[0],{kRowX+kRowW-82,kItemY+14,60,34});
    // Volume: 0..200 %, the slider's middle is 100 % (as received).
    const float frac=float(c.volume)/200.0f,tx=kRowX+250,vy=kItemY+kItemStep;
    b.set_rect(slider_track[0],{tx,vy+27,170,8});
    b.set_rect(slider_fill[0],{tx,vy+27,170*frac<8?8:170*frac,8});
    b.set_rect(slider_knob[0],{tx+170*frac-13,vy+18,26,26});
    char v[16];std::snprintf(v,sizeof v,"%d%%",c.volume);
    b.set_text(set_value[1],v);b.set_text_style(set_value[1],21,0,c.muted_me?kDim:kText,2);
    b.set_rect(set_value[1],{kRowX+430,vy+15,67,36});
    for(int i=0;i<kSliders;i++){show(b,slider_track[i],i==0);show(b,slider_fill[i],i==0);show(b,slider_knob[i],i==0);}
    if(n>2){
        b.set_text(set_value[2],noting?"Open Discord to watch":media_badge(c.p));
        b.set_text_style(set_value[2],21,0,noting?kText:kCoral,2);
        b.set_rect(set_value[2],{kRowX+276,kItemY+kItemStep*2+15,kRowW-298,36});}
    b.set_rect(set_focus,{kRowX,kItemY+kItemStep*prow,kRowW,kItemH});
    show(b,set_focus,true);
}

void render(Builder& b){
    const bool in_call=st.state=='c'||st.state=='j';

    // Independent LIVE pill; card mode never gates it. Both hide under the panel.
    const bool live_on=!open&&st.state!='x'&&st.live[0];
    b.set_text(live_time,st.live);
    char viewers[16];std::snprintf(viewers,sizeof viewers,"%d",int(pill::clamp(float(st.viewers),0,9999)));
    b.set_text(live_count,viewers);
    const int time_len=int(std::strlen(st.live)),count_len=int(std::strlen(viewers));
    if(time_len!=live_time_len||count_len!=live_count_len){
        live_time_len=time_len;live_count_len=count_len;
        // Same ten widest-digit probes as the lab, including proportional fonts where
        // 0 is wider than 8. Never remeasure an actual ticking timer in width mode 0.
        for(int digit=0;digit<10;digit++){
            char t[16]{},c[16]{};
            for(int i=0;i<time_len&&i<15;i++)t[i]=st.live[i]==':'?':':char('0'+digit);
            for(int i=0;i<count_len&&i<15;i++)c[i]=char('0'+digit);
            b.set_text(live_time_probes[digit],t);b.set_text(live_count_probes[digit],c);
        }
        live_time_w=pill::snap(pill::get(pill::FontSize)*.70f*time_len);
        live_count_w=pill::snap(pill::get(pill::FontSize)*.70f*count_len);
        live_probe_wait=3;
    }
    if(live_on)place_live(b);
    if(live_mic){
        art(b,live_mic,st.me=='o'?"mic":"mic_off");
        b.set_tint(live_mic,st.me=='o'?pill_color(pill::MicR,pill::MicG,pill::MicB,pill::MicAlpha):
            pill_color(pill::MutedR,pill::MutedG,pill::MutedB,pill::MicAlpha));
    }
    void* const live_parts[]={live_icon,live_time,live_eye,live_count,live_mic};
    for(void* w:live_parts)show(b,w,live_on);
    show(b,live_background,live_on&&live_background_ready);
    for(int i=0;i<10;i++){show(b,live_time_probes[i],live_on);show(b,live_count_probes[i],live_on);}

    // C: who is talking; "Always" lists the call with the talkers first, with the ring and bars only
    // on the talkers. The card takes no input, so its order may follow who talks; the call page's rows
    // keep the core's stable order (ovl35). Keep the 56 px rings and 60 px row stride.
    const bool always=st.set[3]==2;
    int talking=0;bool talks[kTalkRows]={};
    for(int pass=0;pass<2;pass++)
        for(int i=0;i<st.count&&talking<kTalkRows;i++){
            const bool t=st.people[i].flag=='t';
            if(pass==0?!t:(t||!always))continue;
            set_avatar(b,talk_avatar[talking],st.people[i]);
            b.set_text(talk_name[talking],st.people[i].name);
            talks[talking]=t;
            ++talking;}
    const bool card_on=!open&&in_call&&st.glance&&st.set[3]!=0&&talking>0;
    const float ch=kCardPadding+60.0f*talking;
    const int corner=st.set[kCardCorner];
    const float cx=corner%2?kCardX:31;
    const float inset=live_on&&corner==st.set[kPillCorner]?pill::get(pill::Height)+14:kCardY;
    const float cy=corner<2?inset:1080-inset-ch;
    if(talking){char bg[16];std::snprintf(bg,sizeof bg,"glance_%d",talking);art(b,card,bg);}
    b.set_rect(card,{cx,cy,kCardW,ch});
    for(int i=0;i<kTalkRows;i++){
        const float c=cy+44+60.0f*i;
        b.set_rect(talk_avatar[i],{cx+27,c-25,50,50});
        b.set_rect(talk_ring[i],{cx+24,c-28,56,56});
        b.set_rect(talk_name[i],{cx+91,c-18,160,36});
        b.set_rect(talk_bars[i],{cx+256,c-15,30,30});
        const bool on=card_on&&i<talking;
        show(b,talk_avatar[i],on);show(b,talk_ring[i],on&&talks[i]);show(b,talk_name[i],on);show(b,talk_bars[i],on&&talks[i]);}
    show(b,card,card_on);

    // A: the panel (call page, Chat, Mentions, or the mini settings). ovl37: or a person's actions.
    const int sheet_at=psheet&&in_call?find_person(puser):-1;
    if(psheet&&sheet_at<0)psheet=false; // they left the call (or we did)
    const bool sheet=open&&!settings&&page==0&&psheet;
    const bool call_page=open&&!settings&&page==0&&!sheet;
    if(title_mode!=(settings?0:1)){ // the call page's title shares its line with the timer, under the tabs
        title_mode=settings?0:1;
        b.set_rect(title,settings?Rect{kDockX+37,kDockY+40,kDockW-74,54}:Rect{kDockX+37,kTitleY,kDockW-74-170,kTitleH});
        b.set_text_style(title,settings?40:32,1,kWhite);
        b.set_text_valign(title,settings?0:1);} // bottom-aligned with the timer on the call page only
    b.set_text(title,settings?"Settings":sheet?crowd[sheet_at].p.name:in_call?st.call:"Not in a call");
    if(std::strcmp(st.timer,timer_shown)){
        const bool format=std::strlen(st.timer)!=std::strlen(timer_shown);
        std::snprintf(timer_shown,sizeof timer_shown,"%s",st.timer);b.set_text(timer,st.timer);
        if(format){ // a new format: its widest text on the probe, measured two frames on (layout first)
            char widest[16];int i=0;for(;st.timer[i]&&i<15;i++)widest[i]=st.timer[i]==':'?':':'8';widest[i]=0;
            b.set_text(timer_probe,widest);probe_wait=2;
            timer_w=0;for(const char* c=st.timer;*c;c++)timer_w+=*c==':'?7:14; // until measured: 25 px digits
            place_timer(b);}}
    show(b,timer_probe,call_page&&in_call);
    // The people: a window of kRows over everyone in the call (ovl37), the focused one always inside it.
    if(focus>=kTiles&&(!in_call||focus-kTiles>=ncrowd))focus=in_call&&ncrowd?kTiles+ncrowd-1:tile_last; // that person left
    person_window();
    for(int i=0;i<kRows;i++){
        const int at=ptop+i;
        const bool used=in_call&&at<ncrowd;
        if(used){
            const Person& who=crowd[at].p;
            set_avatar(b,row_avatar[i],who);
            b.set_text(row_name[i],who.name);
            art(b,row_icon[i],who.flag=='m'?"mic_off":who.flag=='d'?"headphones_off":"bars");}
        // ovl38: speaking in place: the ring round the avatar, the row's coral wash, and the bars icon in
        // coral as a level bar (12..36 px tall from its foot, by level 1..5). The row stays where it is.
        const int level=used?talk_level(crowd[at].p.id):0;
        const bool talk=level>0;
        const float ry=kRowY+kRowStep*i,bar=talk&&crowd[at].p.flag!='m'&&crowd[at].p.flag!='d'?12.0f+6.0f*float(level-1):36.0f;
        b.set_tint(row_icon[i],talk?kCoral:kDim);
        b.set_rect(row_icon[i],{kRowX+kRowW-66,ry+48+36-bar,36,bar});
        b.set_tint(row_bg[i],talk?kTalkWash:Color{});
        const bool on=call_page&&used;
        show(b,row_bg[i],on);show(b,row_avatar[i],on);show(b,row_name[i],on);
        show(b,row_icon[i],on);show(b,row_ring[i],on&&talk);
        char badge[64]="";
        if(used)person_note(crowd[at],badge,sizeof badge);
        b.set_text(row_badge[i],badge);
        show(b,row_badge[i],on&&badge[0]);
    }
    // Media status: the focused person's ring, the watch note (in place of the badge), the frame.
    const int fr=call_page?focused_row():-1,fv=fr-ptop; // fv: the focused person's row on screen
    if(fr>=0)b.set_rect(row_focus,{kRowX-6,kRowY+kRowStep*fv-6,kRowW+12,kRowH+12});
    show(b,row_focus,fr>=0);
    const bool note=fr>=0&&watch_until&&b.now_ms()<watch_until&&!std::strcmp(watch_user,crowd[fr].p.id);
    if(note){
        b.set_rect(watch_note,{kRowX+150,kRowY+kRowStep*fv+88,kRowW-150-20,34});
        show(b,row_badge[fv],false);}
    show(b,watch_note,note);
    const bool frame_on=fr>=0&&!kb&&overlay_video_on()&&fpoll.state==Frame::fresh&&!std::strcmp(fpoll.user,crowd[fr].p.id);
    if(frame_on){
        if(fpoll.mtime!=frame_shown){ // a newer frame: clear first, the same path again does nothing
            char p[160];
            if(frame_path(fpoll.user,p,sizeof p)){b.set_image(frame_img,"");b.set_image(frame_img,p);}
            frame_shown=fpoll.mtime;}
        b.set_rect(frame_img,{kFrameX,kRowY+kRowStep*fv,kFrameW,kFrameH});}
    else frame_shown=-1;
    show(b,frame_img,frame_on);
    const bool muted=st.me=='m'||st.me=='d';
    art(b,tile_icon[0],muted?"mic_off":"mic");
    b.set_tint(tile_icon[0],muted?kLeaveInk:kOnline);
    art(b,tile_icon[1],st.me=='d'?"headphones_off":"headphones");
    b.set_text(tile_label[0],muted?"Unmute":"Mute");
    b.set_text(tile_label[1],st.me=='d'?"Undeafen":"Deafen");
    b.set_text(tile_label[2],st.live[0]?"Stop":"Go Live");
    b.set_text(tile_label[3],"Leave");
    b.set_text(tile_sub,st.live[0]?st.live:st.quality);
    const int n=in_call?(ncrowd-ptop<kRows?ncrowd-ptop:kRows):0;
    // ovl37: more people than rows: which ones show, under the rows ("5-8 of 20 people").
    const bool more=call_page&&in_call&&ncrowd>kRows;
    const float more_y=kRowY+kRowStep*n-4;
    const float tiles_top=kRowY+kRowStep*n+(n?10:0)+(more?30:0);
    const float pages_end=render_pages(b);
    if(more){ // head_sub is the pages' header line: free on the call page
        char shown[64];std::snprintf(shown,sizeof shown,"%d\xe2\x80\x93%d of %d%s people \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 to see all",ptop+1,ptop+n,ncrowd,crowd_line_only?"+":""); // ovl38: "8+" from a full line
        b.set_text(head_sub,shown);b.set_rect(head_sub,{kRowX+8,more_y,kRowW-16,28});show(b,head_sub,true);}
    if(settings)place(b,0,settings_end());
    else if(page>0)place(b,0,pages_end);
    else if(sheet)place(b,0,kItemY+kItemStep*(person_actions(crowd[sheet_at])-1)+kItemH);
    else if(in_call){
        place(b,tiles_top,tiles_top+kTileH);
    }
    else place(b,0,kDockY+130);
    const bool tiles_on=call_page&&in_call;
    for(int i=0;i<kTiles;i++){show(b,tile[i],tiles_on);show(b,tile_icon[i],tiles_on);show(b,tile_label[i],tiles_on);}
    show(b,tile_sub,tiles_on);show(b,tile_focus,tiles_on&&focus<kTiles);
    show(b,dock,open);show(b,dock_mid,open);show(b,dock_end,open);show(b,title,open&&(settings||page==0));show(b,clock,call_page&&in_call&&st.timer[0]);show(b,timer,call_page&&in_call);
    show(b,rule,open);

    render_settings(b);
    if(sheet)render_person(b,crowd[sheet_at]);

    // Hints: Cross, Circle and Options (Chat and Mentions: the action, L1/R1, Close); their words follow the page.
    const bool lists=!settings&&page>0;
    b.set_text(hint_text[0],settings?"Select":page==3?(vmode==1?"Show":"Join"):page==2?"Open":page==1?"Type":"Select");
    art(b,hint_icon[0],!settings&&page==1?"glyph_triangle":"glyph_cross");
    b.set_text(hint_text[1],(settings&&!expanded)||sheet?"Back":"Close");
    const bool help_hint=settings&&!settings_help&&!expanded&&!recording&&selected_help();
    b.set_text(hint_text[2],help_hint?"Help":lists?"Tabs":"Settings");
    art(b,hint_icon[2],help_hint?"glyph_triangle":lists?"chip_l1r1":"chip_options");

    b.set_text(hint_text[3],!settings&&page==3?kVoiceModeNames[(vmode+1)%kVoiceModes]:in_call?"Call chat":"Back");
    art(b,hint_icon[3],"glyph_square");
    bool act=settings?!settings_help:page==0||(page==1?chat_ready():page==3?vcount()>0&&!voice_loading():chat.nmen>0);
    bool fourth=!settings&&!kb&&((page==1&&chat.focus[0])||page==3); // another chat than the default; Voice's next list
    if(!settings&&prof[0]&&(page==kActivityPage||page==kFriendsPage)){ // ovl35, the card: Message, Back, Call
        act=fourth=lists_ok;
        b.set_text(hint_text[0],"Chat");b.set_text(hint_text[1],"Back"); // "Chat": the 50 px word slot of this layout
        b.set_text(hint_text[3],"Call");}
    else if(!settings&&page==kActivityPage){ // ovl35: Join (Cross), Close (Circle), Profile (Triangle)
        const ovl_friend* v=asel<vlists.nf?&vlists.f[asel]:nullptr;
        act=lists_ok&&v&&joinable(*v)&&!voice_loading();
        b.set_text(hint_text[0],"Join");
        fourth=lists_ok&&vlists.nf>0;
        b.set_text(hint_text[3],"Profile");art(b,hint_icon[3],"glyph_triangle");}
    else if(!settings&&page==kFriendsPage){ // ovl35: Chat (Cross), Close (Circle), Call (Square)
        act=fourth=lists_ok&&vlists.np>0;
        b.set_text(hint_text[0],"Chat");
        b.set_text(hint_text[3],"Call");}
    const bool hints[4]={act,true,!settings||help_hint,fourth};
    for(int i=0;i<4;i++){
        const bool on=open&&hints[i];
        show(b,hint_icon[i],on);show(b,hint_text[i],on);}
    render_kb(b);
    render_status(b);
}

}  // namespace

void reset(){
    st=State{};chat.n=chat.nmen=chat.unseen=0;chat.kind='-';chat.chan[0]=chat.title[0]=chat.sub[0]=chat.icon[0]=chat.focus[0]=0;
    page=scroll=men_sel=men_top=0;men_id[0]=last_focus[0]=pend_chan[0]=0;pend_until=0;reveal=0;pill_x=-1;slide_t=99;
    std::memset(&vlists,0,sizeof vlists);lists_ok=false;vmode=0;vpend[0]=gpend[0]=0;vpend_until=gpend_until=0;
    for(int m=0;m<kVoiceModes;m++){vsel[m]=vtop[m]=0;vsel_id[m][0]=0;}
    nvexp=nvrows=0;vsel_member[0]=0;for(ServerPick& p:vpicks)p.guild[0]=p.chan[0]=0;
    asel=atop=0;asel_id[0]=prof[0]=0;fsel=ftop=0;fsel_id[0]=fnote[0]=0;fnote_until=0;for(bool& d:row_dim)d=false;
    ncrowd=ptop=tile_last=stick_y=0;psheet=false;puser[0]=0;prow=0;nuaud=0;ntmarks=0;
    tabs_bg=tab_on=tab_badge=tab_count=head_icon=head_title=head_sub=men_focus=in_field=in_text=in_kb=empty_text=nullptr;
    for(void*& w:page_word)w=nullptr;
    for(MsgRow& r:mrow)r=MsgRow{};
    rows_layout=0;strip_page=-1;title_mode=1;for(bool& m:row_mine)m=false;
    for(auto& s:line_size)s[0]=s[1]=0;
    for(bool& x:row_wide)x=false;
    kb_channel[0]=0;
    open=false;focus=0;stick=0;settings=false;settings_help=false;tab=row=option=0;expanded=false;frame_now=0;alive_at=0;seen[0]=0;
    for(Pending& p:pending)p=Pending{};
    audio_pick=AudioPick{};
    recording=record_release=false;recorder=ButtonRecorder{};combo_save=recorded_combo=0;combo_next=combo_deadline=0;combo_status="";
    for(void*& w:combo_note)w=nullptr;
    chip_l1=chip_r1=set_focus=drop_bg=drop_on=drop_check=nullptr;
    for(int i=0;i<kTabCount;i++)tab_pill[i]=tab_word[i]=nullptr;
    for(int i=0;i<kSettingRows;i++)set_bg[i]=set_name[i]=set_value[i]=set_chevron[i]=set_toggle[i]=nullptr;
    for(int i=0;i<kSliders;i++)slider_track[i]=slider_fill[i]=slider_knob[i]=nullptr;
    for(int j=0;j<kOptions;j++)drop_word[j]=nullptr;
    nitro_note[0]=nitro_note[1]=nullptr;
    kb=false;kb_text[0]=0;kb_len=kb_chars=kb_caret=0;kb_shift=kb_page=0;kb_row=1;kb_col=0;kb_x=0.5f;kb_sx=kb_sy=0;
    kb_field=kb_input=kb_pages=kb_hl=kb_measure=kb_bar=nullptr;kb_blink=kb_hold=0;kb_shown[0]=0;kb_style=-1;
    dock=dock_mid=dock_end=title=clock=timer=timer_probe=tile_sub=tile_focus=rule=nullptr;std::snprintf(timer_shown,sizeof timer_shown,"\x01");probe_wait=0;timer_w=0;
    pill::preset(2);
    card=live_background=live_icon=live_time=live_eye=live_count=live_mic=nullptr;
    for(void*& w:live_time_probes)w=nullptr;
    for(void*& w:live_count_probes)w=nullptr;
    live_time_len=live_count_len=live_probe_wait=0;live_time_w=live_count_w=0;
    live_cached_corner=-1;live_cached_width=-1;live_background_ready=false;live_image_path[0]=0;
    for(int i=0;i<kRows;i++)row_bg[i]=row_avatar[i]=row_ring[i]=row_name[i]=row_icon[i]=row_badge[i]=nullptr;
    row_focus=watch_note=frame_img=nullptr;watch_until=0;watch_user[0]=0;fpoll=FramePoll{};frame_shown=-1;
    frame_stat=real_frame_stat;frame_wall=real_wall_s;
    for(int i=0;i<kTiles;i++)tile[i]=tile_icon[i]=tile_label[i]=nullptr;
    for(int i=0;i<4;i++)hint_icon[i]=hint_text[i]=nullptr;
    for(int i=0;i<kTalkRows;i++)talk_avatar[i]=talk_ring[i]=talk_name[i]=talk_bars[i]=nullptr;
    status_bg=status_icon=status_text=nullptr;status_until=0;status_note[0]=0;status_art="mic";status_seen=false;
    last_call_state='-';last_me='o';
}

bool build(Builder& b){
    pill::preset(2);
    // A: the panel, back to front.
    dock=image(b,{kDockX,kDockY,kDockW,40},"dock_top");
    dock_mid=image(b,{kDockX,kDockY+40,kDockW,kDockH-80},"dock_mid");
    dock_end=image(b,{kDockX,kDockY+kDockH-40,kDockW,40},"dock_bottom");
    title=label(b,{kDockX+37,kTitleY,kDockW-74-170,kTitleH},32,1,kWhite); // the call page's: under the tabs, with the timer at its right
    clock=image(b,{kRowX+kRowW-130-34,kTitleY,26,26},"clock");
    if(clock)b.set_tint(clock,kDim);
    timer=label(b,{kRowX+kRowW-130,kTitleY+12,130,kTitleH},25,3,kDim,2); // right-aligned; placed by place_timer
    timer_probe=label(b,{kRowX,kTitleY,300,kTitleH},25,3,Color{1,1,1,0}); // inkless: measures the widest timer text
    b.set_text_valign(title,1);b.set_text_valign(timer,1); // accepted on 13.00, no visible effect: kept so every load matches the measured state
    for(int i=0;i<kRows;i++){
        const float y=kRowY+kRowStep*i;
        row_bg[i]=image(b,{kRowX,y,kRowW,kRowH},"row");
        row_avatar[i]=b.add_image({kRowX+16,y+13,kAvatar,kAvatar},"");
        row_ring[i]=image(b,{kRowX+16,y+13,kAvatar,kAvatar},"ring");
        row_name[i]=label(b,{kRowX+150,y+40,280,52},27,3,kWhite);
        row_icon[i]=image(b,{kRowX+kRowW-66,y+48,36,36},"bars");
    }
    const char* icons[kTiles]={"mic","headphones","golive","leave"};
    const char* tiles[kTiles]={"tile","tile","tile_live","tile_leave"};
    const Rect at{0,0,1,1}; // place() puts them under the rows
    for(int i=0;i<kTiles;i++){
        tile[i]=image(b,at,tiles[i]);
        tile_icon[i]=image(b,at,icons[i]);
        if(i==3&&tile_icon[i])b.set_tint(tile_icon[i],kLeaveInk);
        tile_label[i]=label(b,at,19,3,i==3?kLeaveInk:kWhite,1);
    }
    tile_sub=label(b,at,14,0,kWhite,1);
    tile_focus=image(b,at,"tile_focus");
    rule=image(b,at,"line");
    const char* glyphs[4]={"glyph_cross","glyph_circle","chip_options","glyph_square"};
    const char* words[4]={"Select","Close","Settings","Chat"};
    for(int i=0;i<4;i++){
        hint_icon[i]=image(b,at,glyphs[i]);
        hint_text[i]=label(b,at,21,3,kText,0,words[i]);
    }

    for(void*& w:combo_note)w=label(b,{kRowX+22,kItemY,kRowW-44,32},23,0,kDim);
    // The mini settings, back to front (placed in render_settings).
    chip_l1=image(b,at,"chip_l1");chip_r1=image(b,at,"chip_r1");
    for(int i=0;i<kTabCount;i++){
        char name[16];std::snprintf(name,sizeof name,"pill_%d",i==2?76:int(kTabs[i].w));
        tab_pill[i]=image(b,at,name);
        tab_word[i]=label(b,at,18,3,kWhite,1,kTabs[i].name);}
    for(int i=0;i<kSettingRows;i++){
        set_bg[i]=image(b,at,"setting_row");
        set_name[i]=label(b,at,22,3,kWhite);
        set_value[i]=label(b,at,21,0,kText,2);
        set_chevron[i]=image(b,at,"chevron_down");
        if(set_chevron[i])b.set_tint(set_chevron[i],kDim);
        set_toggle[i]=image(b,at,"toggle_off");}
    for(int i=0;i<kSliders;i++){
        slider_track[i]=image(b,at,"slider_track");slider_fill[i]=image(b,at,"slider_fill");
        slider_knob[i]=image(b,at,"slider_knob");}
    set_focus=image(b,at,"setting_focus");
    drop_bg=image(b,at,"dropdown_3");drop_on=image(b,at,"option_on");drop_check=image(b,at,"check");
    for(int j=0;j<kOptions;j++)drop_word[j]=label(b,at,21,3,kWhite);
    nitro_note[0]=label(b,at,19,3,kText,0,"Needs Nitro or a boosted server");
    nitro_note[1]=label(b,at,19,0,kDim);
    for(void* w:set_name)if(!w)return false;
    for(void* w:drop_word)if(!w)return false;

    // LIVE pill, independent of the talking card (placed in place_live).
    live_background=b.add_image(at,"");live_icon=image(b,at,"golive");
    const float live_size=pill::get(pill::FontSize);const int live_weight=int(pill::get(pill::FontWeight));
    const auto live_ink=pill_color(pill::TextR,pill::TextG,pill::TextB,pill::TextAlpha);
    live_time=label(b,at,live_size,live_weight,live_ink,int(pill::get(pill::TimeAlign)));
    live_eye=image(b,at,"eye");live_count=label(b,at,live_size,live_weight,live_ink,1);
    live_mic=image(b,at,"mic");
    if(live_icon)b.set_tint(live_icon,pill_color(pill::LiveR,pill::LiveG,pill::LiveB,pill::LiveAlpha));
    if(live_eye)b.set_tint(live_eye,pill_color(pill::EyeR,pill::EyeG,pill::EyeB,pill::EyeAlpha));
    for(int i=0;i<10;i++){
        live_time_probes[i]=label(b,{0,0,512,96},live_size,live_weight,Color{1,1,1,0});
        live_count_probes[i]=label(b,{0,0,256,96},live_size,live_weight,Color{1,1,1,0});
        if(!live_time_probes[i]||!live_count_probes[i])return false;
    }
    b.set_text_valign(live_time,2);b.set_text_valign(live_count,2);

    // C: the talking-only card.
    card=image(b,{kCardX,kCardY,kCardW,148},"glance_2");
    for(int i=0;i<kTalkRows;i++){
        const float c=kCardY+44+60.0f*i;
        talk_avatar[i]=b.add_image({kCardX+27,c-25,50,50},"");
        talk_ring[i]=image(b,{kCardX+24,c-28,56,56},"ring_small");
        talk_name[i]=label(b,{kCardX+91,c-18,160,36},21,3,kWhite);
        talk_bars[i]=image(b,{kCardX+256,c-15,30,30},"bars");
        if(talk_bars[i])b.set_tint(talk_bars[i],kCoral);
    }

    // The status strip (render_status): mic state and call changes while the panel is closed.
    status_bg=image(b,{kStatusX,kStatusY,kStatusW,kStatusH},"setting_row");
    status_icon=image(b,{kStatusX+16,kStatusY+10,30,30},"mic_off");
    status_text=label(b,{kStatusX+58,kStatusY+5,kStatusW-58-16,40},22,3,kWhite);
    if(status_text)b.set_text_valign(status_text,2);

    // The tabs, Chat and Mentions (placed in render_pages).
    tabs_bg=image(b,{kRowX,kStripY,kRowW,kStripH},"tabs_bg");
    tab_on=image(b,at,"tab_on");
    for(int i=0;i<kPages;i++)page_word[i]=label(b,at,kTabFont,3,kDim,1,kPageNames[i]);
    tab_badge=image(b,at,"badge_dot");
    tab_count=label(b,at,18,1,kWhite,1);
    head_icon=image(b,at,"hash_icon");
    head_title=label(b,at,32,1,kWhite);
    head_sub=label(b,at,20,0,kDim);
    for(MsgRow& r:mrow){
        r.bg=image(b,at,"msg_row");
        r.avatar=b.add_image(at,"");
        r.name=label(b,at,25,3,kWhite);
        r.time=label(b,at,19,0,kDim,2);
        r.text=label(b,at,24,0,kText);
        r.chip=image(b,at,"chip_you");
        r.loc=label(b,at,19,0,kDim);}
    men_focus=image(b,at,"men_focus");
    in_field=image(b,at,"chat_field");
    in_text=label(b,at,24,0,kDim);
    in_kb=image(b,at,"kb_glyph");
    if(in_kb)b.set_tint(in_kb,kDim);
    empty_text=label(b,at,26,3,kDim,1);

    // Call media status (render): badges under the names, the focused person's ring, the watch
    // note, and the experimental still frame (left of the panel). 7 widgets.
    for(int i=0;i<kRows;i++)row_badge[i]=label(b,{kRowX+150,kRowY+kRowStep*i+88,200,34},19,1,kCoral);
    row_focus=image(b,at,"men_focus");
    watch_note=label(b,at,19,3,kText,0,"Open Discord to watch");
    frame_img=b.add_image({kFrameX,kRowY,kFrameW,kFrameH},"");

    // The keyboard, on top of everything (placed in render_kb).
    kb_field=image(b,{kKbX,kKbFieldY,kKbW,kKbFieldH},"kb_field");
    kb_input=label(b,{kKbX+28,kKbFieldY+14,kKbW-56,46},30,3,kWhite);
    kb_pages=image(b,{kKbX,kKbY,kKbW,kKbH},"kb_lower");
    kb_hl=image(b,at,"kb_hl_1");
    kb_measure=label(b,{kKbTextX,kKbFieldY+14,kKbW-56,46},kKbTextSize,3,Color{1,1,1,0});
    kb_bar=image(b,at,"kb_caret");if(kb_bar)b.set_tint(kb_bar,kCoral);

    // Text is the overlay's job; pictures may be missing on a firmware without ImageBox.
    if(!title||!timer||!tile_sub||!live_time||!live_count)return false;
    for(void* w:row_name)if(!w)return false;
    for(void* w:tile_label)if(!w)return false;
    for(void* w:talk_name)if(!w)return false;
    if(!kb_input||!head_title||!in_text||!empty_text||!tab_count||!status_text)return false;
    for(const MsgRow& r:mrow)if(!r.name||!r.time||!r.text||!r.loc)return false;
    for(void* w:page_word)if(!w)return false;
    for(void* w:combo_note)if(!w)return false;
    render(b);
    return true;
}

namespace {
// cmd.bin holds one command: wait for the core's echoed identity before the next write.
void send_audio(Builder& b){
    if(!audio_pick.active)return;
    if(frame_now>=audio_pick.until||!st.audio_wire){audio_pick.active=false;return;}
    if(frame_now<audio_pick.next)return;
    const AudioOption& d=audio_pick.device;
    char command[48];
    if(d.choice==4&&st.audio_vid[audio_pick.direction]!=d.vid)std::snprintf(command,sizeof command,"set usb_%s_vid %d",audio_pick.direction?"out":"in",d.vid);
    else if(d.choice==4&&st.audio_pid[audio_pick.direction]!=d.pid)std::snprintf(command,sizeof command,"set usb_%s_pid %d",audio_pick.direction?"out":"in",d.pid);
    else{
        std::snprintf(command,sizeof command,"set %s %d",audio_pick.direction?"speaker":"microphone",d.choice);
        audio_pick.active=false;
    }
    b.send(command);audio_pick.next=frame_now+30;
}

// A slider's next value: by one, or on its grid (Discord volume: 5 %).
int stepped(int s,int change){
    const int v=st.set[s],step=kSettings[s].step;
    if(step<=1)return v+change;
    if(kSettings[s].min==0&&kSettings[s].max==100&&step==5)return ovl_volume_step(v,change); // src/overlay_lists.h
    return change>0?(v/step+1)*step:((v+step-1)/step-1)*step;
}

void apply(int s,int v,Builder& b){
    const Setting& set=kSettings[s];
    v=v<set.min?set.min:v>set.max?set.max:v;
    if(v==st.set[s])return;
    st.set[s]=v;
    pending[s]={v,frame_now+kPendingFrames};
    char command[48];std::snprintf(command,sizeof command,"set %s %d",set.key,v);
    b.send(command);
    if(s==5)b.set_hold((v+3)*100);
    if(s==kOpenMode||s==kOpenCombo)b.set_open(st.set[kOpenMode],std::uint32_t(st.set[kOpenCombo]));
    if(s==kMuteChord)b.set_mute_chord(kMuteMasks[v]);
}

// Typing. ponytail: no caret blink, no key repeat.
void kb_type(const char* s){
    const int n=int(std::strlen(s));
    if(kb_chars>=kKbMax||kb_len+n>int(sizeof kb_text)-1)return;
    std::memmove(kb_text+kb_caret+n,kb_text+kb_caret,std::size_t(kb_len-kb_caret+1));
    std::memcpy(kb_text+kb_caret,s,std::size_t(n));
    kb_len+=n;kb_caret+=n;kb_chars++;
    if(kb_shift==1&&n==1&&s[0]>='A'&&s[0]<='Z')kb_shift=0; // one-shot: used by a letter
}
void kb_erase(){
    if(!kb_caret)return;
    const int p=cp_before(kb_text,kb_caret);
    std::memmove(kb_text+p,kb_text+kb_caret,std::size_t(kb_len-kb_caret+1));
    kb_len-=kb_caret-p;kb_caret=p;kb_chars--;
}
void kb_move_caret(int dir){
    if(dir<0&&kb_caret)kb_caret=cp_before(kb_text,kb_caret);
    else if(dir>0&&kb_caret<kb_len){int n;cp_at(kb_text,kb_caret,&n);kb_caret+=n;}
}
void kb_shift_key(){if(!kb_page)kb_shift=kb_shift==0?1:kb_shift==1?2:0;} // twice in a row: caps lock

void kb_send(Builder& b){
    if(!kb_len)return;
    b.send_text(kb_text,kb_channel);
    kb_text[0]=0;kb_len=kb_chars=kb_caret=0;kb_shift=0;kb_page=0;
    kb=false;
}

void kb_press(Builder& b){
    if(kb_row<4){char one[2];kb_type(key_text(kb_row,kb_col,one));return;}
    switch(kFuncs[kb_col].fn){
    case Fn::shift:kb_shift_key();break;
    case Fn::page:kb_page^=1;break;
    case Fn::space:kb_type(" ");break;
    case Fn::back:kb_erase();break;
    case Fn::left:kb_move_caret(-1);break;
    case Fn::right:kb_move_caret(1);break;
    case Fn::send:kb_send(b);break;}
}

// The keyboard's buttons (the panel stays captured; Options taps do nothing here).
void kb_pad(std::uint32_t down,float lx,float ly,Builder& b){
    if(down&kCircle){kb=false;render(b);return;}
    int dx=((down&kRight)?1:0)-((down&kLeft)?1:0),dy=((down&kDown)?1:0)-((down&kUp)?1:0);
    // The stick: a step at once, then steps while held (after 300 ms; faster the further it
    // is pushed), along its stronger axis. Up is negative. The D-pad repeats in the engine.
    const float ax=lx<0?-lx:lx,ay=ly<0?-ly:ly,big=ax>ay?ax:ay;
    int sx=0,sy=0;
    if(big>kStickMove){if(ax>=ay)sx=lx<0?-1:1;else sy=ly<0?-1:1;}
    if(sx||sy){
        if(sx!=kb_sx||sy!=kb_sy){kb_sx=sx;kb_sy=sy;kb_hold=0;dx+=sx;dy+=sy;}
        else{const int every=big>0.95f?4:big>0.8f?6:9;if(++kb_hold>=18&&(kb_hold-18)%every==0){dx+=sx;dy+=sy;}}}
    else if(big<kStickRest){kb_sx=kb_sy=0;kb_hold=0;}
    dx=dx<0?-1:dx>0?1:0;dy=dy<0?-1:dy>0?1:0;
    if(!down&&!dx&&!dy)return;
    kb_blink=0;
    if(dx){const int n=key_count(kb_row);kb_col=((kb_col+dx)%n+n)%n;kb_x=key_center(kb_row,kb_col);}
    if(dy){const int r=kb_row+dy;if(r>=0&&r<5){kb_row=r;kb_col=key_near(r,kb_x);}}
    if(down&kSquare)kb_erase();
    if(down&kTriangle)kb_type(" ");
    if(down&kL1)kb_move_caret(-1);
    if(down&kR1)kb_move_caret(1);
    if(down&kL2)kb_shift_key();
    if(down&kCross)kb_press(b);
    if(down&kR2)kb_send(b);
    if(!kb){render(b);return;} // sent
    if(!(down&~(kLeft|kUp|kRight|kDown))){place_hl(b);show(b,kb_bar,true);return;} // a move only
    render_kb(b);
}

// The mini settings' buttons. ponytail: the D-pad only; the stick moves the call page's tiles.
void settings_pad(std::uint32_t down,Builder& b){
    if(settings_help){
        if(down&kCircle){settings_help=false;render(b);}
        return;
    }
    if((down&kTriangle)&&!expanded&&selected_help()){
        settings_help=true;render(b);return;
    }
    const Tab& t=kTabs[tab];
    const int s=setting_at(t,row);
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0);
    const int change=((down&kRight)?1:0)-((down&kLeft)?1:0);
    if(expanded){
        const char* names[kOptions];int current=0;
        const int count=choices(s,names,current);
        // Above 720p · 30 fps the note under the choices says what it needs; one Select picks.
        if(down&kCircle)expanded=false;
        else if(move&&count)option=((option+move)%count+count)%count;
        else if(down&kCross){
            if(s==kInput||s==kOutput){
                const int dir=s==kOutput;
                if(option<st.audio[dir].count){
                    const AudioOption d=st.audio[dir].options[option];
                    if(d.choice==5)return; // listed for information: the note says why, the list stays up
                    if(d.choice==4){audio_pick={true,dir,d,frame_now,frame_now+600};send_audio(b);}
                    else{
                        audio_pick.active=false;
                        char command[48];std::snprintf(command,sizeof command,"set %s %d",dir?"speaker":"microphone",d.choice);
                        b.send(command);}
                }
            }
            else if(s>=0)apply(s,kSettings[s].min+option,b);
            else{
                char command[48];
                if(option>=st.devices)std::snprintf(command,sizeof command,"bt disconnect");
                else std::snprintf(command,sizeof command,"bt connect %s",st.dev_addr[option]);
                if(option>=st.devices||std::strcmp(st.dev_addr[option],st.connected))b.send(command);}
            expanded=false;}
        render(b);return;}
    if(down&kCircle){settings=false;render(b);return;}
    const int switch_tab=((down&kR1)?1:0)-((down&kL1)?1:0);
    if(switch_tab){tab=((tab+switch_tab)%kTabCount+kTabCount)%kTabCount;row=0;render(b);return;}
    const int n=rows_in(t);
    if(move&&n)row=((row+move)%n+n)%n;
    if(s>=0&&change){
        const Kind k=kind_of(s);
        if(k==Kind::slider||k==Kind::stepper)apply(s,stepped(s,change),b);}
    if(down&kCross){
        if(s==kSetButtons){
            recording=true;recorder=ButtonRecorder{};combo_status="";
            pending[kOpenMode]=Pending{};pending[kOpenCombo]=Pending{};
            b.set_recording(true);
        }else if(s==kBluetooth){
            st.bt_on=!st.bt_on;
            pending[kSettingCount]={st.bt_on,frame_now+kPendingFrames*4}; // the adapter takes a few seconds
            b.send(st.bt_on?"bt on":"bt off");}
        else if(s>=0&&kind_of(s)==Kind::toggle)apply(s,!st.set[s],b);
        else if(can_open(s)){
            const char* names[kOptions];int current=0;
            const int count=choices(s,names,current);
            expanded=true;option=current<count?current:0;
            if(s==kInput||s==kOutput)b.send("usb scan");}} // one scan now, not at the next poll
    if(move||change||(down&kCross))render(b);
}
}  // namespace

void on_gesture(Gesture gesture,Builder& b){
    if(gesture==Gesture::Mute){ // the mute chord, panel closed: toggle the mic, never open the panel
        if(open||recording||record_release||st.state=='x')return;
        if(st.state!='c'&&st.state!='j'){status_flash(b,"Not in a call","mic_off");render_status(b);return;}
        b.send("mute");
        // What the core will answer ("mute" unmutes a muted or deafened mic); its line confirms it.
        status_flash(b,st.me=='o'?"Muted":"Mic on",st.me=='o'?"mic_off":"mic");
        render_status(b);
        return;}
    if(gesture==Gesture::ForcedClose){
        recording=record_release=false;recorder=ButtonRecorder{};
        combo_save=recorded_combo=0;combo_next=combo_deadline=0;combo_status="";
        b.set_recording(false);
        open=false;
    }else{
        if(recording||record_release)return;
        if(!open&&st.state=='x')return; // the core is gone: nothing to show or do
        open=!open;
    }
    focus=0;stick=stick_y=0;tile_last=0;ptop=0;psheet=false;settings=false;settings_help=false;expanded=false;kb=false;page=0; // the draft stays
    b.set_capture(open);
    render(b);
}

// Switches the tab. Mentions seen: the badge goes and the core is told.
void set_page(int to,Builder& b){
    if(to!=page){reveal=2;pill_from=pill_x<0?pill_target():pill_x;slide_t=0;prof[0]=0;psheet=false;} // a profile card (or a person's actions) closes with its tab
    page=to;
    if(page==2&&chat.unseen>0){chat.unseen=0;b.send("seen");}
    if(page>=3&&!lists_ok)b.send("lists"); // the core writes lists.bin on change: ask once when none came
    render(b);
}

void open_kb(const char* channel,const char* name,Builder& b){
    kb=true;std::snprintf(kb_channel,sizeof kb_channel,"%s",channel);std::snprintf(kb_title,sizeof kb_title,"%s",name);
    kb_x=key_center(kb_row,kb_col);render(b);
}

// Chat: up/down scroll through the fetched messages; Triangle types in this chat.
void chat_pad(std::uint32_t down,Builder& b){
    const int move=((down&kDown)?-1:0)+((down&kUp)?1:0); // up: older
    if(move){
        const int to=scroll+move<0?0:scroll+move>max_scroll()?max_scroll():scroll+move;
        if(to!=scroll){scroll=to;render(b);}}
    if((down&kTriangle)&&chat_ready())open_kb(chat.chan,chat.title,b);
    if((down&kSquare)&&chat.focus[0]){b.send("chat back");chat.focus[0]=0;render(b);} // back to the call's chat (or the app's)
}

// Mentions: up/down select; Cross opens that chat (the core fetches it; the Chat tab waits for it).
void men_pad(std::uint32_t down,Builder& b){
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0);
    if(move&&chat.nmen){
        const int to=men_sel+move<0?0:men_sel+move>=chat.nmen?chat.nmen-1:men_sel+move;
        if(to!=men_sel){men_sel=to;std::snprintf(men_id,sizeof men_id,"%s",chat.men[to].id);render(b);}}
    if((down&kCross)&&chat.nmen&&men_sel<chat.nmen){
        const Men& m=chat.men[men_sel];
        char command[64];
        if(std::snprintf(command,sizeof command,"chat %s %s",m.chan,m.id)>=48)return; // cmd.bin holds 47
        b.send(command);
        std::snprintf(pend_chan,sizeof pend_chan,"%s",m.chan);
        char server[72],chan[72];split_place(m.place,server,sizeof server,chan,sizeof chan);
        std::snprintf(pend_title,sizeof pend_title,"%s",chan[0]?chan:m.name);
        std::snprintf(pend_sub,sizeof pend_sub,"%s",server[0]?server:"Direct message");
        pend_until=frame_now+kPendFrames;
        scroll=0;last_focus[0]=0;
        set_page(1,b);}
}

// Voice: Square cycles channels / servers / friends; up/down select; Cross joins that channel (or that
// friend's call), or on Servers shows that server's channels. The core does the leave and the join and
// goes back to the call we were in when the new one fails (overlay.log says why).
// Channels (ovl35): Triangle expands or collapses the selected channel (on a person: their channel);
// Right expands, Left collapses. The selection stays on that channel's row and the window does not
// jump: only when the row would leave the four shown does it scroll (voice_clamp).
bool voice_tree_pad(std::uint32_t down,Builder& b){
    if(vmode!=0||!nvrows||!(down&(kTriangle|kLeft|kRight)))return false;
    int& sel=vsel[0];
    if(sel>=nvrows)sel=nvrows-1;
    const VRow row=vrows[sel];
    const ovl_channel& c=vlists.v[row.ch];
    const bool open_now=channel_open(c.id);
    const bool want=(down&kTriangle)?!open_now:(down&kRight)!=0;
    if(want==open_now||(want&&!c.users)){ // nothing to show, or already so
        if(!want&&row.mem>=0){sel=find_vrow(c.id,"");remember_vsel(sel);render(b);}
        return true;}
    set_channel_open(c.id,want);
    build_vrows();
    sel=find_vrow(c.id,"");if(sel<0)sel=0; // on the channel's own row either way
    remember_vsel(sel);
    render(b);
    return true;
}

void voice_pad(std::uint32_t down,Builder& b){
    if(down&kSquare){vmode=(vmode+1)%kVoiceModes;render(b);return;}
    if(voice_tree_pad(down,b))return;
    const int n=vcount();int& sel=vsel[vmode];
    const int move=((down&kDown)?1:0)-((down&kUp)?1:0)+((down&kR2)?kMsgRows:0)-((down&kL2)?kMsgRows:0); // ovl37: L2/R2 a page
    if(move&&n){
        const int to=sel+move<0?0:sel+move>=n?n-1:sel+move;
        if(to!=sel){
            sel=to;
            if(vmode==0)remember_vsel(sel);else std::snprintf(vsel_id[vmode],sizeof vsel_id[vmode],"%s",vid(vmode,sel));
            render(b);}}
    if(!(down&kCross)||!n||sel>=n||voice_loading())return;
    char command[64];
    if(vmode==1){
        const ovl_guild& g=vlists.g[sel];
        if(std::snprintf(command,sizeof command,"guild %s",g.id)>=48)return; // cmd.bin holds 47
        b.send(command);
        remember_server_pick(); // the server we leave: where its cursor was
        std::snprintf(gpend,sizeof gpend,"%s",g.id);gpend_until=frame_now+kGuildFrames;
        vmode=0;vsel[0]=vtop[0]=0;vsel_member[0]=0;
        std::snprintf(vsel_id[0],sizeof vsel_id[0],"%s",server_pick(g.id)); // found again when its lists come
        render(b);return;}
    // Channels: the row's channel (a person's row joins where they are), empty ones too.
    const char* guild=vlists.guild;
    const char* chan=vid(0,sel);
    if(!chan[0]||(vlists.current[0]&&!std::strcmp(chan,vlists.current)))return; // already in it
    if(std::snprintf(command,sizeof command,"join %s %s",guild[0]?guild:"0",chan)>=48)return; // cmd.bin holds 47
    b.send(command);
    std::snprintf(vpend,sizeof vpend,"%s",chan);vpend_until=frame_now+kJoinFrames;
    render(b);
}

void person_pad(std::uint32_t down,float ly,Builder& b); // ovl37: a person's actions (below)
void on_pad(std::uint32_t down,float lx,float ly,Builder& b){
    if(!open||recording||record_release||combo_save)return;
    const bool repeated=down&kPadRepeat;down&=~kPadRepeat; // the engine's repeat of a held button
    if(kb){kb_pad(down,lx,ly,b);return;}
    if(down&kOptionsButton){settings=!settings;settings_help=false;tab=row=0;expanded=false;render(b);return;}
    if(settings){settings_pad(down,b);return;}
    if((down&kCircle)&&prof[0]&&(page==kActivityPage||page==kFriendsPage)){prof[0]=0;render(b);return;} // the profile card: back to the list
    if((down&kCircle)&&psheet&&page==0){psheet=false;render(b);return;} // ovl37: a person's actions: back to the list
    if(down&kCircle){on_gesture(Gesture::Chord,b);return;}
    if(down&(kL1|kR1)){ // a held L1/R1 does not cycle the tabs: only new presses switch
        const int by=((down&kR1)?1:0)-((down&kL1)?1:0);
        if(by&&!repeated){set_page((page+by+kPages)%kPages,b);return;}
        if(repeated)return;}
    if(page==1){chat_pad(down,b);return;}
    if(page==2){men_pad(down,b);return;}
    if(page==3){voice_pad(down,b);return;}
    if(page==kActivityPage){activity_pad(down,b);return;}
    if(page==kFriendsPage){friends_pad(down,b);return;}
    if(psheet){person_pad(down,ly,b);return;}
    // The call page (ovl37): Up/Down (D-pad or stick; L2/R2 four at a time) go through everyone in the
    // call and down to the tiles; Left/Right move along the tiles. Before, Left/Right/Up/Down all
    // cycled the tiles and only people with a stream or camera in the four rows shown.
    const int dir=lx<-kStickMove?-1:lx>kStickMove?1:0,diry=ly<-kStickMove?-1:ly>kStickMove?1:0;
    const int across=(dir&&dir!=stick?dir:0)+((down&kRight)?1:0)-((down&kLeft)?1:0);
    const int by=(diry&&diry!=stick_y?diry:0)+((down&kDown)?1:0)-((down&kUp)?1:0)+((down&kR2)?kRows:0)-((down&kL2)?kRows:0);
    if(dir||(lx>-kStickRest&&lx<kStickRest))stick=dir;
    if(diry||(ly>-kStickRest&&ly<kStickRest))stick_y=diry;
    const bool in=st.state=='c'||st.state=='j';
    bool moved=false;
    if(by&&in)moved=move_person(by);
    else if(across&&focus<kTiles){focus=((focus+across)%kTiles+kTiles)%kTiles;tile_last=focus;moved=true;}
    if(moved)render(b);
    if((down&kCross)&&in){
        const int r=focused_row();
        if(r>=0){psheet=true;prow=0;std::snprintf(puser,sizeof puser,"%s",crowd[r].p.id);render(b);} // ovl37: their actions
        else if(focus<kTiles)b.send(kCommands[focus]);}
}

// ovl37: a person's actions. Up/Down pick one; Cross flips Mute for me (on Volume: back to 100 %; on Watch:
// the note, as before: nothing plays here); Left/Right step the volume by 10 %; Circle goes back to the list.
void person_pad(std::uint32_t down,float ly,Builder& b){
    const int at=find_person(puser);
    if(at<0){psheet=false;render(b);return;}
    const Caller& c=crowd[at];
    const int n=person_actions(c);
    const int diry=ly<-kStickMove?-1:ly>kStickMove?1:0;
    const int move=(diry&&diry!=stick_y?diry:0)+((down&kDown)?1:0)-((down&kUp)?1:0);
    if(diry||(ly>-kStickRest&&ly<kStickRest))stick_y=diry;
    const int change=((down&kRight)?1:0)-((down&kLeft)?1:0);
    char command[48];
    if(move){const int to=prow+move<0?0:prow+move>=n?n-1:prow+move;if(to!=prow){prow=to;render(b);}}
    int volume=-1,muted=-1;
    if(prow==1&&change){volume=c.volume+change*kVolumeStep;volume=volume<0?0:volume>200?200:volume;if(volume==c.volume)volume=-1;}
    if(down&kCross){
        if(prow==0)muted=c.muted_me?0:1;
        else if(prow==1&&c.volume!=100)volume=100;
        else if(prow==2){watch_in_app(at,b);return;}}
    if(volume<0&&muted<0)return;
    if(volume>=0)std::snprintf(command,sizeof command,"uvol %s %d",c.p.id,volume);
    else std::snprintf(command,sizeof command,"umute %s %d",c.p.id,muted);
    b.send(command);
    if(UserAudio* u=user_audio(c.p.id,true)){ // ovl38: this person's record only; nobody else's is touched
        if(volume>=0)u->want_volume=volume;
        if(muted>=0)u->want_muted=muted;
        u->until=frame_now+kUserPendFrames;u->next=frame_now+kUserResendFrames;}
    sync_user_audio(false);
    render(b);
}

// The core is gone (state x): close an open panel so the game gets its pad back.
void go_inert(Builder& b){
    recording=record_release=false;combo_save=0;b.set_recording(false);
    if(!open)return;
    open=settings=settings_help=expanded=kb=false;
    b.set_capture(false);
}

void on_text(const char* line,Builder& b){
    // Only the beat changed (the digit after the state, every second): alive, nothing to draw.
    char now[2048];
    std::snprintf(now,sizeof now,"%s",line?line:"");
    if(now[0]&&now[1]&&now[2]&&now[3]>='0'&&now[3]<='9')std::memmove(now+3,now+4,std::strlen(now+4)+1);
    const bool same=!std::strcmp(now,seen);
    std::snprintf(seen,sizeof seen,"%s",now);
    if(same&&!combo_save&&st.state!='x'){alive_at=frame_now;return;}
    const int hold=st.set[5];
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,3); // state parse
    char focused_user[24]="";const int focused_at=focused_row();
    {const char* u=focused_person_user();if(u)std::snprintf(focused_user,sizeof focused_user,"%s",u);}
    if(!parse(line,st))return;
    build_crowd();sync_user_audio(false); // ovl38: the line is not lists.bin: the records only apply
    note_line_only(b);
    note_talkers(); // ovl38: speaking marks, by user id (the rows keep their order)
    if(focused_user[0])refocus_person(focused_user,focused_at); // ovl35: the cursor stays on that person
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,4); // parsed; reconcile UI state
    // Only the actual core echo acknowledges a save, before optimistic values merge.
    if(combo_save==1&&st.set[kOpenCombo]==recorded_combo){combo_save=2;combo_next=0;}
    if(combo_save==2&&st.set[kOpenMode]==1){combo_save=0;combo_status="Custom buttons saved";}
    alive_at=frame_now;
    for(int i=0;i<kSettingCount;i++){ // confirmed, or given up on: the core's value again
        Pending& p=pending[i];
        if(!p.until)continue;
        if(frame_now>=p.until||st.set[i]==p.value)p.until=0;else st.set[i]=p.value;}
    Pending& bt=pending[kSettingCount];
    if(bt.until){if(frame_now>=bt.until||st.bt_on==(bt.value!=0))bt.until=0;else st.bt_on=bt.value!=0;}
    if(expanded){
        const char* names[kOptions];int current=0;
        const int count=choices(setting_at(kTabs[tab],row),names,current);
        if(!count)expanded=false;else if(option>=count)option=count-1;
    }
    if(row>=rows_in(kTabs[tab])){row=rows_in(kTabs[tab])-1;expanded=false;}
    if(st.set[5]!=hold)b.set_hold((st.set[5]+3)*100);
    b.set_open(st.set[kOpenMode],std::uint32_t(st.set[kOpenCombo]));
    {const int m=st.set[kMuteChord];b.set_mute_chord(m>=0&&m<int(sizeof kMuteMasks/sizeof*kMuteMasks)?kMuteMasks[m]:0);}
    // The status strip: a call joined or left, or the mic changed (here, the app, the DualSense mute button).
    if(st.state!='x'){
        const bool was_in=last_call_state=='c'||last_call_state=='j',in=st.state=='c'||st.state=='j';
        if(status_seen){
            char text[72];
            if(in&&st.state!=last_call_state){
                std::snprintf(text,sizeof text,"%s%s",st.state=='c'?"In call: ":"Joining ",st.call[0]?st.call:"voice");
                status_flash(b,text,mic_art(st.me));}
            else if(!in&&was_in)status_flash(b,"Left the call","leave");
            else if(in&&st.me!=last_me)status_flash(b,mic_word(st.me),mic_art(st.me));}
        status_seen=true;last_call_state=st.state;last_me=st.me;}
    if(st.state=='x')go_inert(b);
    if(st.state!='c'&&st.state!='j'&&!kb_channel[0])kb=false; // the draft stays
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,5); // widget updates
    render(b);
    overlay::hook_diag::stage(overlay::hook_diag::text_feed,6); // widget updates returned
}

// A new chat feed: the chat's messages and the mentions. The view stays on what it showed.
void on_chat(const char* feed,Builder& b){
    char anchor[24]="",sel[24]="";
    if(scroll>0&&chat.n>scroll)std::snprintf(anchor,sizeof anchor,"%s",chat.msgs[chat.n-1-scroll].id);
    std::snprintf(sel,sizeof sel,"%s",men_id);
    char was_chan[24];std::snprintf(was_chan,sizeof was_chan,"%s",chat.chan);
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,3); // chat parse
    if(!parse_chat(feed,chat))return;
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,4); // parsed; reconcile selection
    if(std::strcmp(was_chan,chat.chan))scroll=0;
    else if(anchor[0]){
        scroll=0;
        for(int i=0;i<chat.n;i++)if(!std::strcmp(chat.msgs[i].id,anchor)){scroll=chat.n-1-i;break;}}
    if(chat.focus[0]&&std::strcmp(chat.focus,last_focus)){ // Open chat: the mentioned message shows, with what follows it
        for(int i=0;i<chat.n;i++)if(!std::strcmp(chat.msgs[i].id,chat.focus)){
            scroll=chat.n-1-(i+1<chat.n?i+1:i);break;}}
    std::snprintf(last_focus,sizeof last_focus,"%s",chat.focus);
    if(scroll>max_scroll())scroll=max_scroll();
    if(pend_chan[0]&&!std::strcmp(chat.chan,pend_chan))pend_chan[0]=0; // it arrived
    men_sel=0;
    for(int i=0;i<chat.nmen;i++)if(!std::strcmp(chat.men[i].id,sel)){men_sel=i;break;}
    if(chat.nmen)std::snprintf(men_id,sizeof men_id,"%s",chat.men[men_sel].id);else men_id[0]=0;
    if(open&&page==2&&chat.unseen>0){chat.unseen=0;b.send("seen");} // read as they come in
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,5); // widget updates
    render(b);
    overlay::hook_diag::stage(overlay::hook_diag::chat_feed,6); // widget updates returned
}

// A new lists feed (lists.bin): the selections stay on the same channel, server or friend.
void on_lists(const char* feed,Builder& b){
    overlay::hook_diag::stage(overlay::hook_diag::lists_feed,3); // lists parse
    char focused_user[24]="";const int focused_at=focused_row();
    {const char* u=focused_person_user();if(u)std::snprintf(focused_user,sizeof focused_user,"%s",u);}
    if(!ovl_lists_decode(feed,&vlists))return;
    lists_ok=true;
    build_crowd();sync_user_audio(true); // ovl37: the call's people (K records); ovl38: per-person records
    if(focused_user[0])refocus_person(focused_user,focused_at);
    overlay::hook_diag::stage(overlay::hook_diag::lists_feed,4); // parsed; reconcile selection
    { // Channels (a tree): the same person's row, else their channel's; it keeps its place in the window.
        const int offset=vsel[0]-vtop[0];
        build_vrows();
        int found=vsel_id[0][0]?find_vrow(vsel_id[0],vsel_member):-1;
        if(found<0&&vsel_id[0][0]&&vsel_member[0]){found=find_vrow(vsel_id[0],"");vsel_member[0]=0;} // they left: their channel
        if(found>=0){vsel[0]=found;vtop[0]=found-offset>0?found-offset:0;}
        else if(vsel_id[0][0]){vsel[0]=vtop[0]=0;vsel_id[0][0]=vsel_member[0]=0;} // it went: back to the top
        if(vsel[0]>=nvrows)vsel[0]=nvrows>0?nvrows-1:0;
    }
    for(int m=1;m<kVoiceModes;m++){
        int found=-1;
        for(int i=0;vsel_id[m][0]&&i<vcount(m);i++)if(!std::strcmp(vid(m,i),vsel_id[m])){found=i;break;}
        if(found>=0)vsel[m]=found;
        else if(vsel_id[m][0]){vsel[m]=0;vtop[m]=0;vsel_id[m][0]=0;} // it went: back to the top
        if(vsel[m]>=vcount(m))vsel[m]=vcount(m)>0?vcount(m)-1:0;
    }
    { // Activity: the same friend; one who left voice gives the cursor to the row now in their place.
        int found=-1;
        for(int i=0;asel_id[0]&&i<vlists.nf;i++)if(!std::strcmp(vlists.f[i].user,asel_id)){found=i;break;}
        if(found>=0)asel=found;
        if(asel>=vlists.nf)asel=vlists.nf>0?vlists.nf-1:0;
        if(found<0)std::snprintf(asel_id,sizeof asel_id,"%s",asel<vlists.nf?vlists.f[asel].user:"");
        if(prof[0]&&!roster_of(prof)&&!voice_of(prof))prof[0]=0; // no longer a friend: the card closes
    }
    { // Friends: the list re-sorts as people come online; the cursor stays on the same friend, at the
      // same place in the window (the rows around it move, not the cursor).
        const int offset=fsel-ftop;
        int found=-1;
        for(int i=0;fsel_id[0]&&i<vlists.np;i++)if(!std::strcmp(vlists.p[i].user,fsel_id)){found=i;break;}
        if(found>=0){fsel=found;ftop=found-offset>0?found-offset:0;}
        if(fsel>=vlists.np)fsel=vlists.np>0?vlists.np-1:0;
        if(found<0)std::snprintf(fsel_id,sizeof fsel_id,"%s",fsel<vlists.np?vlists.p[fsel].user:"");
    }
    if(gpend[0]&&!std::strcmp(vlists.guild,gpend))gpend[0]=0; // the server asked for shows
    // The join's outcome: in that channel, or failed (the header says why; the core went back).
    if(vpend[0]&&((vlists.current[0]&&!std::strcmp(vlists.current,vpend))||!std::strncmp(vlists.status,"error:",6)))vpend[0]=0;
    overlay::hook_diag::stage(overlay::hook_diag::lists_feed,5); // widget updates
    if(open&&(page>=3||page==0))render(b); // ovl37: the call page lists the K records too
    overlay::hook_diag::stage(overlay::hook_diag::lists_feed,6); // widget updates returned
}

void on_tick(std::uint64_t frame,Builder& b){
    frame_now=frame;
    if(recording){
        const auto previous=recorder.combo;
        const int result=recorder.poll(b.held_buttons(),b.now_ms());
        if(result){
            recording=false;record_release=true;
            if(result<0)combo_status="Recording cancelled";
            else{recorded_combo=result;combo_save=1;combo_next=0;combo_deadline=frame_now+600;combo_status="Saving custom buttons...";}
        }
        if(result||previous!=recorder.combo)render(b);
    }
    if(record_release&&!b.held_buttons()){record_release=false;b.set_recording(false);render(b);}
    if(combo_save){
        if(frame_now>=combo_deadline){combo_save=0;combo_status="Save failed. Set buttons again.";render(b);}
        else if(frame_now>=combo_next){
            char command[48];std::snprintf(command,sizeof command,"set %s %d",combo_save==1?"overlay_combo":"overlay_open",combo_save==1?recorded_combo:1);
            b.send(command);combo_next=frame_now+60;}
    }else{const bool audio_busy=audio_pick.active;send_audio(b);if(!audio_busy)resend_user_audio(b);} // one cmd.bin command a tick
    if(expire_talk()&&open)render(b); // ovl38: a speaking mark's hold ran out: its row redraws once
    if(open&&slide_t<kSlide){ // the tab highlight slides to its tab
        const float t=float(++slide_t)/kSlide,e=1-(1-t)*(1-t);
        pill_x=pill_from+(pill_target()-pill_from)*e;
        b.set_rect(tab_on,{pill_x,kStripY+4,kTabOnW,56});}
    if(reveal&&open&&!--reveal)render(b); // the content, laid out by now
    if(live_probe_wait&&!open&&st.state!='x'&&st.live[0]&&!--live_probe_wait){
        float tw=0,cw=0;
        for(int i=0;i<10;i++){
            const float t=b.text_width(live_time_probes[i]),c=b.text_width(live_count_probes[i]);
            if(std::isfinite(t)&&t>tw&&t<400)tw=t;
            if(std::isfinite(c)&&c>cw&&c<200)cw=c;
        }
        if(tw>0)live_time_w=pill::snap(tw+.5f);
        if(cw>0)live_count_w=pill::snap(cw+.5f);
        place_live(b);
    }
    if(probe_wait&&open&&!--probe_wait){ // the widest timer text, laid out by now
        const float w=b.text_width(timer_probe);
        if(w>0){timer_w=w;place_timer(b);}}
    if(pend_chan[0]&&frame_now>=pend_until){pend_chan[0]=0;if(open)render(b);} // the chat never came: what the core shows
    if(vpend[0]&&frame_now>=vpend_until){vpend[0]=0;if(open&&page==3)render(b);} // the join's outcome never came
    if(gpend[0]&&frame_now>=gpend_until){gpend[0]=0;if(open&&page==3)render(b);} // the server never came: what the core shows
    if(kb&&open&&kb_bar){ // the caret blinks (0.5 s on, 0.5 s off) while no key is pressed
        if(++kb_blink>=30&&kb_blink%30==0)show(b,kb_bar,(kb_blink/30)%2==0);}
    if(status_until&&b.now_ms()>=status_until)render_status(b); // the 5 s note ends
    if(fnote_until&&frame_now>=fnote_until){fnote_until=0;if(open&&page==kFriendsPage)render(b);} // ovl35: "Calling ..." ends
    if(watch_until&&b.now_ms()>=watch_until){watch_until=0;watch_user[0]=0;if(open)render(b);} // the note ends
    { // experimental still frames: only with the pref on and a person with media focused (else no file access)
        const bool want=open&&!settings&&page==0&&!kb&&overlay_video_on();
        if(poll_frame(fpoll,want,want?focused_media_user():nullptr,b.now_ms())&&open)render(b);}
    if(st.state!='x'&&frame_now-alive_at>kStaleFrames){ // no beat: as if the core quit
        st.state='x';
        go_inert(b);
        render(b);}
}

}}  // namespace oui::app
