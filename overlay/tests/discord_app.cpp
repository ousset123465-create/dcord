// SPDX-License-Identifier: GPL-3.0-or-later
// The Discord overlay UI against a fake Builder: the core's line, the talking card, the
// call panel, its tiles and focus.
#include "../src/app/overlay_ui.hpp"
static char pill_test_dir[160]{};
#define LIVE_PILL_HOST
#define LIVE_PILL_DIR pill_test_dir
#include "../src/app/discord_app.inc"
#include <cassert>
#include <dirent.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
struct Widget {
    bool label=false, image=false, visible=true;
    char text[2200]="", path[160]="";
    oui::Rect r{};
    int valign=0,weight=0,align=0;float size=0;
    oui::Color tint{},ink{};
};
Widget widgets[224];
int used=0;

void* add(bool label,bool image,const oui::Rect* r,const char* text){
    assert(used<224); // the engine's limit
    Widget& w=widgets[used++];
    w=Widget{};w.label=label;w.image=image;w.r=*r;
    std::snprintf(image?w.path:w.text,image?160:2200,"%s",text?text:"");
    return &w;
}
void* add_panel(void*,const oui::Rect* r,const oui::Color*){return add(false,false,r,nullptr);}
void* add_label(void*,void*,const oui::Rect* r,const char* t){return add(true,false,r,t);}
void* add_image(void*,const oui::Rect* r,const char* p){return add(false,true,r,p);}
bool set_text(void*,void* w,const char* t){std::snprintf(static_cast<Widget*>(w)->text,2200,"%s",t);return true;}
bool set_visible(void*,void* w,bool on){if(w)static_cast<Widget*>(w)->visible=on;return true;}
bool set_color(void*,void*,const oui::Color*){return true;}
bool set_image(void*,void* w,const char* p){std::snprintf(static_cast<Widget*>(w)->path,160,"%s",p);return true;}
bool set_tint(void*,void* w,const oui::Color* c){static_cast<Widget*>(w)->tint=*c;return true;}
bool set_style(void*,void* w,float size,int weight,const oui::Color* c,int align){
    auto& item=*static_cast<Widget*>(w);item.size=size;item.weight=weight;item.ink=*c;item.align=align;return true;}
bool set_rect(void*,void* w,const oui::Rect* r){static_cast<Widget*>(w)->r=*r;return true;}
int hold_ms=600;
bool set_hold(void*,int ms){hold_ms=ms;return true;}
bool capturing=false;
char sent[64]="";
bool set_capture(void*,bool on){capturing=on;return true;}
std::vector<std::string> sends; // every command, in order (ovl38: two people's commands stay distinct)
bool send(void*,const char* t){std::snprintf(sent,sizeof sent,"%s",t);sends.push_back(t);return true;}
int sends_of(const char* t){int n=0;for(const std::string& s:sends)n+=s==t;return n;}
char sent_text[9000]="",sent_channel[32]="";int sent_texts=0;
bool send_text(void*,const char* t,const char* c){std::snprintf(sent_text,sizeof sent_text,"%s",t);std::snprintf(sent_channel,sizeof sent_channel,"%s",c);++sent_texts;return true;}
float text_width(void*,void* l){return 15.f*float(std::strlen(static_cast<Widget*>(l)->text));} // 15 px a byte
bool set_valign(void*,void* l,int v){static_cast<Widget*>(l)->valign=v;return true;}
std::uint32_t fake_held=0;
std::uint64_t fake_now=100000;
std::uint32_t configured_mask=0x100;
bool recorder_active=false;
bool set_open(void*,int mode,std::uint32_t combo){configured_mask=oui::open_buttons(mode,combo);return true;}
bool set_recording(void*,bool on){recorder_active=on;return true;}
std::uint32_t held_buttons(void*){return fake_held;}
std::uint64_t clock_ms(void*){return fake_now;}
std::uint32_t mute_chord_mask=0xffffffffu;
bool set_mute_chord(void*,std::uint32_t m){mute_chord_mask=m;return true;}
float sw(void*){return 1920;}
float sh(void*){return 1080;}
char logged[256]="";int logs=0;
bool log_line(void*,const char* t){std::snprintf(logged,sizeof logged,"%s",t);++logs;return true;}
const oui::Builder::Vt vt{add_panel,add_label,set_text,set_visible,set_color,sw,sh,set_capture,send,
                          add_image,set_image,set_tint,set_style,set_rect,set_hold,send_text,text_width,set_valign,set_open,set_recording,held_buttons,clock_ms,set_mute_chord,log_line};
// The experimental frame poll against a fake file system and wall clock.
bool fake_frame_exists=false;long long fake_frame_mtime=0,fake_wall=1'800'000'000;unsigned fake_stats=0;char fake_stat_path[200]="";
bool fake_stat(const char* p,long long& m){++fake_stats;std::snprintf(fake_stat_path,sizeof fake_stat_path,"%s",p);if(!fake_frame_exists)return false;m=fake_frame_mtime;return true;}
long long fake_wall_s(){return fake_wall;}

Widget* w(void* p){return static_cast<Widget*>(p);}
bool shows(const char* text){
    for(int i=0;i<used;i++)if(widgets[i].visible&&widgets[i].label){
        char normalized[2200];std::snprintf(normalized,sizeof normalized,"%s",widgets[i].text);
        for(char* p=normalized;*p;++p)if(*p=='\n')*p=' ';
        if(!std::strcmp(normalized,text))return true;
    }
    return false;}
bool ends(const char* s,const char* tail){
    const std::size_t a=std::strlen(s),b=std::strlen(tail);return a>=b&&!std::strcmp(s+a-b,tail);}
}

int main(){
    using namespace oui::app;
    // A missing appended field keeps unity; future appended fields are ignored.
    State parsed;
    assert(parse("3|c|o|1||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",parsed));
    assert(parsed.set[kHeadsetVolume]==10&&parsed.set[2]==5&&parsed.bt_on);
    assert(parse("3|c|o|1||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1.4.999|1~~|",parsed));
    assert(parsed.set[kHeadsetVolume]==4&&parsed.set[2]==5&&parsed.bt_on);
    assert(parsed.audio[0].count==2&&parsed.audio[1].count==2&&!parsed.audio_wire);
    assert(parse("3|c|o|1||0|Call||720p||1~~|11~~Mira~t|4660.22136;in:2:0.0.0~Automatic,3.0.0~AirPods,4.4660.22136~Desk%7C%2C%3B%3A%7E%25;out:1:0.0.0~Automatic,1.0.0~TV / Controller|future",parsed));
    assert(parsed.count==1&&!std::strcmp(parsed.people[0].name,"Mira"));
    assert(parsed.audio_wire&&parsed.audio_vid[0]==4660&&parsed.audio_pid[0]==22136);
    assert(parsed.audio[0].count==3&&parsed.audio[0].selected==2);
    assert(!std::strcmp(parsed.audio[0].options[2].name,"Desk|,;:~%"));
    assert(parsed.audio[1].selected==1&&parsed.audio[1].options[1].choice==1);
    assert(parse("3|c|o|1||0|Call||720p||1~~||1739.5525.2830.3639;in:1:0.0.0~Automatic,4.2830.3639~Jabra;out:2:0.0.0~Automatic,1.0.0~TV,4.1739.5525~DAC",parsed));
    assert(parsed.audio_vid[0]==2830&&parsed.audio_pid[0]==3639);
    assert(parsed.audio_vid[1]==1739&&parsed.audio_pid[1]==5525);
    assert(parsed.audio[0].selected==1&&parsed.audio[1].selected==2);
    assert(parse("3|c|o|0||0|||||0~~||0.0;in:1:0.0.0~Automatic,1.0.0~TV / Controller;out:0:0.0.0~Automatic",parsed));
    assert(parsed.audio[0].count==2&&parsed.audio[0].selected==1);
    assert(parse("3|c|o|0||0|||||0~~||0.0;in:5:0.0.0~Automatic,4.1.1~One,4.2.2~Two,4.3.3~Three,4.4.4~Four,4.5.5~Five,4.6.6~Six;out:0:0.0.0~Automatic",parsed));
    assert(parsed.audio[0].count==kOptions&&parsed.audio[0].selected==5);
    assert(!std::strcmp(parsed.audio[0].options[5].name,"Five"));
    char decoded[40];audio_name("Mic%20%C3%A9%7C",decoded,sizeof decoded);
    assert(!std::strcmp(decoded,"Mic é|"));
    auto audio_line=[&](const std::string& audio){
        const std::string line="3|c|o|0||0|||||0~~||"+audio;
        // Exact allocation lets ASan catch reads past the line's terminating NUL.
        char* wire=new char[line.size()+1];std::memcpy(wire,line.c_str(),line.size()+1);
        assert(parse(wire,parsed));delete[] wire;
        for(const auto& list:parsed.audio){
            assert(list.count>=1&&list.count<=kOptions);
            assert(list.selected>=0&&list.selected<list.count);
            // Truncated lines can retain a valid partial name (even just "A").
            // Complete automatic labels are checked separately below.
            assert(list.options[0].choice==0&&list.options[0].name[0]);
        }
    };
    audio_line("0.0;in:0:0.0.0~Automatic (Desk mic),1.0.0~TV / Controller;out:0:0.0.0~Automatic (ddHiFi DAC),1.0.0~TV / Controller");
    assert(parsed.audio[0].selected==0&&parsed.audio[0].options[0].choice==0);
    assert(!std::strcmp(parsed.audio[0].options[0].name,"Automatic (Desk mic)"));
    assert(!std::strcmp(parsed.audio[1].options[0].name,"Automatic (ddHiFi DAC)"));
    audio_line("0.0;in:0:0.0.0~Automatic (xxxxxxxxxxxxxxxxxxxxxxxxxxx)");
    assert(std::strlen(parsed.audio[0].options[0].name)==39&&parsed.audio[0].options[0].name[38]==')');
    audio_line("0.0;in:0:0.0.0~Automatic (xxxxxxxxxxxxxxxxxxxxxxxxx%C3%A9)");
    assert(std::strlen(parsed.audio[0].options[0].name)==39&&parsed.audio[0].options[0].name[38]==')');
    audio_line("0.0;in:0:0.0.0~Default"); // Old core still gets the new fallback label.
    assert(!std::strcmp(parsed.audio[0].options[0].name,"Automatic"));
    const char* bad_entries[]={
        "4.1.2~", "4.1.2", "4.1~Mic", "4.1.2junk~Mic", "4.1.2.~Mic", "4.1x.2~Mic",
        "x.1.2~Mic", "4.x.2~Mic", "4.1.x~Mic", "-1.1.2~Mic", "9.1.2~Mic",
        "4.-1.2~Mic", "4.1.-2~Mic", "4.65536.2~Mic", "4.1.65536~Mic",
        "999999999999999999999.1.2~Mic", "4.999999999999999999999.2~Mic",
        "4.1.999999999999999999999~Mic", "4.1.2~%", "4.1.2~%E2%8", "4.1.2~%GG",
        "4.1.2~%E2", "4.1.2~%E2%80", "4.1.2~%80", "4.1.2~%FF", "4.1.2~%ED%A0%80"
    };
    for(const char* bad:bad_entries){
        audio_line(std::string("0.0;in:1:0.0.0~Automatic,")+bad+",4.3.4~Good");
        assert(parsed.audio[0].count==2&&parsed.audio[0].selected==0);
        assert(!std::strcmp(parsed.audio[0].options[1].name,"Good"));
        audio_line(std::string("0.0;in:2:0.0.0~Automatic,")+bad+",4.3.4~Good");
        assert(parsed.audio[0].selected==1); // Skipped entries must not retarget the saved selection.
    }
    for(const char* selected:{"-1","99","2147483647","999999999999999999999","nope",""}){
        audio_line(std::string("0.0;in:")+selected+":0.0.0~Automatic,4.1.2~Mic");
        assert(parsed.audio[0].count==2&&parsed.audio[0].selected==0);
    }
    for(const char* bad:{"0", "0.x", "0.0junk", "-1.0", "65536.0", "0.999999999999999999999"}){
        audio_line(std::string(bad)+";in:1:0.0.0~Automatic,4.1.2~Mic");
        assert(!parsed.audio_wire&&parsed.audio[0].selected==0);
    }
    for(const char* bad:{"in0:0.0.0~Automatic", "in:0.0.0~Automatic", "in:0:4.1.2~Mic"}){
        audio_line(std::string("0.0;")+bad);
        assert(parsed.audio[0].count==2&&parsed.audio[0].selected==0);
    }
    audio_line("0.0;in:6:0.0.0~Automatic,4.1.1~One,4.2.2~Two,4.3.3~Three,4.4.4~Four,4.5.5~Five,4.6.6~Six");
    assert(parsed.audio[0].count==kOptions&&parsed.audio[0].selected==0);
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~Headph"); // Line cut mid-name.
    assert(parsed.audio[0].count==2&&!std::strcmp(parsed.audio[0].options[1].name,"Headph"));
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~%E2%8");
    assert(parsed.audio[0].count==1&&parsed.audio[0].selected==0);
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~%");
    assert(parsed.audio[0].count==1);
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~%7C%3B%3A%2C%7E%2E%25");
    assert(!std::strcmp(parsed.audio[0].options[1].name,"|;:,~.%"));
    const std::string complete="4660.22136;in:2:0.0.0~Automatic,3.0.0~Abhiram%E2%80%99s AirPods Pro,4.4660.22136~Headphone Zone;out:1:0.0.0~Automatic,4.1.2~Jabra Evolve2 30 SE";
    audio_line(complete.substr(0,23)); // First nonempty choice-0 name in the truncation sweep.
    assert(parsed.audio[0].count==1&&parsed.audio[0].selected==0);
    assert(!std::strcmp(parsed.audio[0].options[0].name,"A"));
    assert(!std::strcmp(parsed.audio[1].options[0].name,"Automatic")); // Missing direction keeps defaults.
    for(std::size_t cut=0;cut<=complete.size();++cut)audio_line(complete.substr(0,cut));
    audio_line("0.0;in:1:0.0.0~Automatic,4.1.2~"+std::string(2000,'x'));
    assert(parsed.audio[0].count==1); // Oversized fields must not turn into valid partial entries.
    oui::Builder b{&vt,nullptr};
    char temp_dir[]="/tmp/discord-pill-XXXXXX";assert(mkdtemp(temp_dir));
    std::snprintf(pill_test_dir,sizeof pill_test_dir,"%s",temp_dir);
    auto touch=[&](const char* name){char path[240];std::snprintf(path,sizeof path,"%s/%s",temp_dir,name);
        FILE* f=std::fopen(path,"wb");assert(f);std::fputs("sentinel",f);assert(std::fclose(f)==0);};
    reset();
    assert(build(b));
    assert(used==222&&used<=224); // 209 + the status strip (3) + the Voice tab's label (1) + call media status (7) + Activity's and Friends' labels (2, ovl35)
    for(int i=0;i<used;i++)assert(!widgets[i].visible); // nothing before the core says anything

    // In a call, only talkers appear: no call title, self row, header or hints.
    on_text("3|c|o|1||0|Raid Night|42:10|720p \xc2\xb7 30 fps|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t,12~~Kenji~t,13~13_cd~Ana~m,14~14_ef~Theo~-",b);
    assert(w(card)->visible&&!w(live_background)->visible&&!shows("Raid Night"));
    assert(shows("Mira")&&shows("Kenji")&&!shows("You \xc2\xb7 mic on")&&!shows("Hold Options for controls"));
    assert(ends(w(talk_avatar[0])->path,"/av/11_ab.png")&&ends(w(talk_avatar[1])->path,"avatar_none.png")); // not fetched yet
    assert(w(card)->r.h==148&&ends(w(card)->path,"glance_2.png")&&w(talk_ring[0])->r.y==34+16);
    assert(!w(talk_avatar[2])->visible&&!w(dock)->visible);

    // Live and muted: independent compact pill; one-talker card below it.
    on_text("3|c|m|1|18:42|3|Raid Night|1:02:03|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    assert(w(live_background)->visible&&shows("18:42")&&shows("3")&&!shows("Raid Night")&&!shows("You \xc2\xb7 muted"));
    assert(w(card)->r.h==88&&w(card)->r.y==pill::get(pill::Height)+14&&ends(w(live_mic)->path,"mic_off.png"));
    assert(w(live_background)->r.y==0&&w(live_background)->r.h==pill::get(pill::Height)&&w(live_background)->r.x+w(live_background)->r.w==1920);
    on_gesture(oui::Gesture::Chord,b);assert(!w(live_background)->visible&&!w(card)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(w(live_background)->visible&&w(card)->visible);

    // The panel: four rows (talking ring on Mira), the tiles, focus on Mute, capture on.
    on_text("3|c|o|1||0|Raid Night|42:10|720p \xc2\xb7 30 fps|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t,13~13_cd~Ana~m,14~14_ef~Theo~d,15~~Sam~-,16~~Nova~-",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(capturing&&w(dock)->visible&&!w(card)->visible);
    assert(shows("Raid Night")&&shows("42:10")&&shows("Mira")&&shows("Ana")&&shows("Theo")&&shows("Sam")&&!shows("Nova"));
    assert(w(row_ring[0])->visible&&!w(row_ring[1])->visible);
    assert(ends(w(row_icon[1])->path,"mic_off.png")&&ends(w(row_icon[2])->path,"headphones_off.png"));
    assert(shows("Mute")&&shows("Deafen")&&shows("Go Live")&&shows("720p \xc2\xb7 30 fps")&&shows("Leave"));
    // ovl37: five people, four rows: the line under them says which show (30 px more panel).
    assert(shows("1\xe2\x80\x93""4 of 5 people \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 to see all")&&w(head_sub)->r.y==184+143*4-4);
    assert(w(tile_focus)->r.x==1347-6&&w(tile[0])->r.y==184+143*4+10+30&&w(dock_end)->r.y==1066-40&&w(dock_mid)->r.h==1066-34-80);
    on_pad(kUp,0,0,b);assert(focus==kTiles+3&&w(row_focus)->visible&&w(row_focus)->r.y==kRowY+kRowStep*3-6); // Up: Sam, the bottom row
    on_pad(kDown,0,0,b);assert(focus==kTiles+4&&ptop==1&&shows("Nova")&&!shows("Mira")&&w(row_focus)->r.y==kRowY+kRowStep*3-6); // Nova scrolls in
    assert(shows("2\xe2\x80\x93""5 of 5 people \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 to see all"));
    on_pad(kDown,0,0,b);assert(focus==0&&w(tile_focus)->visible&&!w(row_focus)->visible); // below the last: the tiles
    on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);
    assert(focus==kTiles&&ptop==0&&shows("Mira")&&w(row_focus)->r.y==kRowY-6); // up to the first, the window follows
    on_pad(kUp,0,0,b);assert(focus==kTiles); // and stays there
    on_pad(0,0,0.9f,b);on_pad(0,0,0.9f,b);assert(focus==kTiles+1); // the stick down: one step while held
    on_pad(0,0,0,b);on_pad(kR2,0,0,b);assert(focus==kTiles+4); // R2: four at a time (clamped to the last)
    on_pad(kL2,0,0,b);assert(focus==kTiles);on_pad(kR2,0,0,b);on_pad(kR2,0,0,b);assert(focus==0); // past the last: the tiles
    sent[0]=0;on_pad(kUp,0,0,b);on_pad(kCross,0,0,b);assert(!sent[0]); // ovl37: Nova's actions open, nothing sent yet
    assert(psheet&&shows("Nova")&&shows("Mute for me")&&shows("Volume")&&shows("100%")&&!shows("Watch in app")&&!w(tile[0])->visible&&!w(row_bg[0])->visible);
    assert(!std::strcmp(w(hint_text[1])->text,"Back")&&w(set_focus)->visible&&w(set_focus)->r.y==kItemY);
    on_pad(kCircle,0,0,b);assert(!psheet&&open&&focus==kTiles+4&&w(row_bg[0])->visible); // Circle: back to the list, not closed
    on_pad(kDown,0,0,b);assert(focus==0);
    assert(w(tile_focus)->r.x==1347-6&&w(tile[0])->r.y==184+143*4+10+30&&w(dock_end)->r.y==1066-40&&w(dock_mid)->r.h==1066-34-80);
    on_pad(0x80,0,0,b);assert(!std::strcmp(sent,"mute"));
    on_pad(0x4,0,0,b);on_pad(0x80,0,0,b);assert(!std::strcmp(sent,"deafen")&&w(tile_focus)->r.x==1347+132-6);
    on_pad(0,0.9f,0,b);on_pad(0,0.9f,0,b);on_pad(0x80,0.9f,0,b);assert(!std::strcmp(sent,"golive")); // held: one step
    on_pad(0,0,0,b);on_pad(0x1,0,0,b);on_pad(0x1,0,0,b);on_pad(0x1,0,0,b);on_pad(0x80,0,0,b);
    assert(!std::strcmp(sent,"leave")); // left from Mute wraps to Leave
    on_pad(0x40,0,0,b); // Circle closes
    assert(!capturing&&!w(dock)->visible&&!w(tile[0])->visible&&w(card)->visible);
    // One person: the panel ends under them.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~-",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(w(tile[0])->r.y==184+143+10&&w(dock_end)->r.y==184+143+10+140+32+28+70-40&&w(rule)->r.y==184+143+10+172);
    on_gesture(oui::Gesture::Chord,b);

    // Muted and live: the tiles say so.
    on_text("3|c|m|1|0:12|1|Raid Night||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(shows("Unmute")&&shows("Stop")&&shows("0:12")&&ends(w(tile_icon[0])->path,"mic_off.png"));
    on_gesture(oui::Gesture::Chord,b);

    // The card off (Settings, or nobody talking), and out of the call.
    on_text("3|c|o|0||0|Raid Night||720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|14~~Kenji~-",b);
    assert(!w(card)->visible);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    on_gesture(oui::Gesture::Chord,b);
    assert(shows("Not in a call")&&!w(row_bg[0])->visible&&!w(tile[0])->visible&&!w(timer)->visible);
    sent[0]=0;on_pad(0x80,0,0,b);assert(!sent[0]); // nothing to act on
    on_gesture(oui::Gesture::Chord,b);

    // Tabs change display order without changing wire slots.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    on_gesture(oui::Gesture::Chord,b);on_pad(kOptionsButton,0,0,b);
    assert(settings&&tab==0&&shows("Microphone volume")&&shows("Call volume"));
    assert(shows("Discord volume")&&shows("100%")&&shows("Input")&&shows("Output")&&w(slider_knob[2])->visible);
    assert(!shows("Headset volume")); // on the Headset tab now (the Voice tab holds six rows)
    const char* tabs[]={"Voice","Go Live","Overlay","Alerts","Headset"};
    const int voice_rows[]={1,2,kDiscordVolume,kInput,kOutput};
    const int overlay_rows[]={kOpenMode,kSetButtons,5,3,kCardCorner,kPillCorner};
    for(int i=0;i<kTabCount;i++)assert(!std::strcmp(kTabs[i].name,tabs[i]));
    for(int i=0;i<5;i++)assert(kTabs[0].rows[i]==voice_rows[i]);
    for(int i=0;i<6;i++)assert(kTabs[2].rows[i]==overlay_rows[i]);
    assert(rows_in(kTabs[4])==2&&setting_at(kTabs[4],0)==kHeadsetVolume&&setting_at(kTabs[4],1)==kCallMode);
    assert(!std::strcmp(kSettings[kDiscordVolume].key,"discord_volume")&&kSettings[kDiscordVolume].step==5);
    assert(setting_help_text("discord_volume")!=nullptr); // src/settings_help.h has it
    // Discord volume: 0..100 %, 5 % a press, from wherever it is; never past the ends.
    {sent[0]=0;row=2;render(b);
     on_pad(kLeft,0,0,b);assert(!std::strcmp(sent,"set discord_volume 95")&&shows("95%"));
     on_pad(kLeft,0,0,b);assert(!std::strcmp(sent,"set discord_volume 90")&&st.set[kDiscordVolume]==90);
     on_pad(kRight,0,0,b);assert(!std::strcmp(sent,"set discord_volume 95"));
     on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.0.1.37|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
     for(Pending& p:pending)p=Pending{}; // the core's 37 stands (not a value the panel sent)
     on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.0.1.37|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~x",b);
     assert(st.set[kDiscordVolume]==37&&shows("37%"));
     on_pad(kRight,0,0,b);assert(!std::strcmp(sent,"set discord_volume 40"));
     st.set[kDiscordVolume]=100;on_pad(kRight,0,0,b);assert(st.set[kDiscordVolume]==100); // the top: nothing sent
     st.set[kDiscordVolume]=0;sent[0]=0;on_pad(kLeft,0,0,b);assert(!sent[0]&&st.set[kDiscordVolume]==0);
     st.set[kDiscordVolume]=100;for(Pending& p:pending)p=Pending{};row=0;render(b);}
    for(const auto& set:kSettings)assert(std::strcmp(set.key,"golive_method")&&std::strcmp(set.key,"controller_audio"));
    assert(setting_help_text(nullptr)==nullptr&&setting_help_text("absent")==nullptr);
    char wrapped_help[20][512]={},joined_help[2048]={};
    const char* prose=setting_help_text("mic_gain");
    const int help_count=wrap_help(prose,wrapped_help,20,23,kRowW-44);
    for(int i=0;i<help_count;++i){
        assert(help_width(wrapped_help[i],23)<=kRowW-44);
        const auto n=std::strlen(joined_help);
        std::snprintf(joined_help+n,sizeof joined_help-n,"%s%s",i?" ":"",wrapped_help[i]);
    }
    assert(!std::strcmp(joined_help,prose)); // wrapping drops no words

    assert(!std::strcmp(setting_help_id(kInput),"input")&&!std::strcmp(setting_help_id(kOutput),"output"));
    assert(!std::strcmp(setting_help_id(kSetButtons),"record_combo"));
    assert(w(hint_icon[2])->visible&&shows("Help")&&ends(w(hint_icon[2])->path,"glyph_triangle.png"));
    sent[0]=0;on_pad(kTriangle,0,0,b);
    assert(settings_help&&!expanded&&!kb&&!w(set_focus)->visible&&!w(set_bg[0])->visible);
    assert(shows("Microphone volume")&&!w(hint_icon[2])->visible);
    assert(!std::strncmp(w(combo_note[1])->text,"How loud others hear you.",25)); // src/settings_help.h, wrapped
    const int oldrow=row;on_pad(kDown|kRight|kCross|kR1,0,0,b);
    assert(settings_help&&row==oldrow&&tab==0&&!sent[0]);
    on_pad(kCircle,0,0,b);assert(settings&&!settings_help&&w(set_focus)->visible);
    row=1;render(b);assert(w(hint_icon[2])->visible); // every row has help in src/settings_help.h
    on_pad(kTriangle,0,0,b);assert(settings_help);on_pad(kCircle,0,0,b);assert(!settings_help);
    row=0;render(b);
    const float knob=w(slider_knob[0])->r.x;
    on_pad(0x4,0,0,b);assert(!std::strcmp(sent,"set mic_gain 6")&&w(slider_knob[0])->r.x>knob&&shows("120%"));
    // Fast presses: a line from before them does not pull the slider back.
    on_pad(0x4,0,0,b);assert(shows("140%"));
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.6.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    assert(shows("140%"));
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    assert(shows("140%")); // confirmed
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-|0.0;in:1:0.0.0~Automatic,3.0.0~AirPods,4.4660.22136~USB mic;out:0:0.0.0~Automatic,1.0.0~TV / Controller",b);
    row=3;on_pad(0x80,0,0,b);
    assert(shows("USB mic")&&w(drop_check)->r.y==w(drop_bg)->r.y+6+48+10);
    on_pad(0x8,0,0,b);on_pad(0x80,0,0,b);
    assert(!std::strcmp(sent,"set usb_in_vid 4660")&&audio_pick.active);
    on_tick(30,b);assert(!std::strcmp(sent,"set usb_in_vid 4660")); // Not echoed: retry, no overwrite.
    st.audio_vid[0]=4660;on_tick(60,b);assert(!std::strcmp(sent,"set usb_in_pid 22136"));
    st.audio_pid[0]=22136;on_tick(90,b);assert(!std::strcmp(sent,"set microphone 4")&&!audio_pick.active);
    audio_pick={true,1,{4,1739,5525,"DAC"},0,1000};
    on_tick(120,b);assert(!std::strcmp(sent,"set usb_out_vid 1739"));
    st.audio_vid[1]=1739;
    on_tick(150,b);assert(!std::strcmp(sent,"set usb_out_pid 5525"));
    st.audio_pid[1]=5525;
    on_tick(180,b);assert(!std::strcmp(sent,"set speaker 4")&&!audio_pick.active);
    assert(st.audio_vid[0]==4660&&st.audio_pid[0]==22136);
    row=4;on_pad(0x80,0,0,b);on_pad(0x8,0,0,b);on_pad(0x80,0,0,b);
    assert(!std::strcmp(sent,"set speaker 1"));
    // A headset the PS5 holds (choice 5): listed, the note says why, Cross sends nothing and the list stays.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-|0.0;in:0:0.0.0~Automatic;out:0:0.0.0~Automatic,1.0.0~Console (PS5 Settings),5.2385.5828~PS5 uses HyperX Cloud Flight",b);
    row=4;sent[0]=0;on_pad(0x80,0,0,b);
    assert(expanded&&!std::strcmp(sent,"usb scan")); // opening the list scans once
    sent[0]=0;on_pad(0x8,0,0,b);on_pad(0x8,0,0,b);
    assert(shows("PS5 uses HyperX Cloud Flight")&&shows("The PS5 controls this headset")&&shows("Change it in PS5 Settings > Sound"));
    on_pad(0x80,0,0,b);assert(!sent[0]&&expanded&&!audio_pick.active);
    on_pad(0x40,0,0,b);assert(!expanded);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-|0.0;in:1:0.0.0~Automatic,3.0.0~AirPods,4.4660.22136~USB mic;out:0:0.0.0~Automatic,1.0.0~TV / Controller",b);
    row=3;on_pad(0x80,0,0,b);option=2;
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-",b);
    assert(expanded&&option==1&&shows("Automatic")&&shows("TV / Controller")&&!shows("USB mic")); // Hot unplug / old core.
    on_pad(0x40,0,0,b);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.7.5.1.0.3.1.1.1.0.0.1.1|1~68:A5~68:A5^AirPods;00:1B^Buds|11~11_ab~Mira~-",b);
    on_pad(kR1,0,0,b);assert(tab==1&&shows("Stream quality"));
    on_pad(kCross,0,0,b);assert(expanded&&shows("1080p \xc2\xb7 60 fps"));
    assert(!w(nitro_note[0])->visible);
    on_pad(kDown,0,0,b);assert(shows("Needs Nitro or a boosted server"));
    on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"set golive_quality 1")&&!expanded);
    on_pad(kR1,0,0,b);assert(tab==2&&shows("Overlay button")&&shows("Record button combo"));
    assert(shows("Speaker card position")&&shows("Live badge position")&&shows("Button hold time"));
    row=5;on_pad(kCross,0,0,b);assert(expanded&&shows("Bottom left"));
    assert(w(drop_check)->r.y==w(drop_bg)->r.y+6+48+10);
    on_pad(kDown,0,0,b);on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"set overlay_pill_corner 2"));
    row=4;on_pad(kCross,0,0,b);on_pad(kUp,0,0,b);on_pad(kCross,0,0,b);
    assert(!std::strcmp(sent,"set overlay_card_corner 0"));
    row=2;on_pad(kLeft,0,0,b);assert(!std::strcmp(sent,"set overlay_hold 2")&&hold_ms==500);
    on_pad(kR1,0,0,b);assert(tab==3&&shows("Notifications while gaming"));
    assert(w(set_toggle[0])->visible);on_pad(kCross,0,0,b);
    assert(!std::strcmp(sent,"set notify_dm 0"));on_pad(kCross,0,0,b);
    on_pad(kR1,0,0,b);assert(tab==4&&shows("Bluetooth call mode")&&!shows("Bluetooth")&&shows("Headset volume"));
    on_pad(kDown,0,0,b);assert(row==1);
    on_pad(kCross,0,0,b);assert(expanded&&shows("Low latency"));
    on_pad(kDown,0,0,b);on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"set bt_handsfree 1"));
    on_pad(kR1,0,0,b);assert(tab==0&&shows("Microphone volume"));
    on_pad(kCircle,0,0,b);assert(!settings&&w(tile[0])->visible);
    on_gesture(oui::Gesture::Chord,b);
    // Confirm the corner choices, then change the card independently. Legacy position is ignored.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.5.3.1.1.1.0.0.2.0|1~~|11~11_ab~Mira~t",b);
    assert(w(card)->visible&&w(card)->r.x==31&&w(card)->r.y==34);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.3|1~~|11~11_ab~Mira~t",b);
    assert(w(card)->r.x==1574&&w(card)->r.y==1080-34-88);
    // Live: the quality row is fixed.
    on_text("3|c|o|1|0:05|2|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    on_gesture(oui::Gesture::Chord,b);on_pad(0x100,0,0,b);on_pad(kR1,0,0,b);
    sent[0]=0;on_pad(0x80,0,0,b);assert(!sent[0]&&shows("Live now")&&!w(drop_bg)->visible&&!w(set_chevron[0])->visible);
    on_pad(0x40,0,0,b);on_gesture(oui::Gesture::Chord,b);

    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // The core quit: an open panel closes and gives the pad back; nothing opens until it is back.
    on_gesture(oui::Gesture::Chord,b);assert(capturing&&w(dock)->visible);
    on_text("3|x|o|0||0||||||",b);
    assert(!capturing&&!w(dock)->visible&&!w(card)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!capturing&&!w(dock)->visible);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // The core crashed: no new line (no beat) for 10 s acts like the quit line.
    on_tick(1,b);on_text("3|c4|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    assert(w(card)->visible); // the beat digit after the state is ignored
    on_gesture(oui::Gesture::Chord,b);assert(capturing);
    on_tick(300,b);on_text("3|c9|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b); // only the beat
    on_tick(300+60*10,b);assert(capturing); // not yet: 10 s from the last beat
    on_tick(301+60*10,b);assert(!capturing&&!w(dock)->visible&&!w(card)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!capturing);
    on_text("3|c5|o|1||0|Raid Night|1:01|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);assert(w(card)->visible);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // The keyboard: Triangle on the Chat tab opens it for that chat; the call page has none.
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    on_gesture(oui::Gesture::Chord,b);assert(capturing);
    auto pad=[&](std::uint32_t d,float lx=0,float ly=0){on_pad(d,lx,ly,b);};
    auto key=[&](int r,int c){kb_row=r;kb_col=c;kb_x=key_center(r,c);pad(0x80);}; // press that key
    assert(open&&page==0&&!settings&&!settings_help&&!kb);
    pad(kTriangle); // The call page has neither settings help nor a keyboard.
    assert(open&&capturing&&page==0&&!settings&&!settings_help&&!kb);
    assert(w(dock)->visible&&w(tile[0])->visible&&!w(set_focus)->visible);
    assert(!w(kb_field)->visible&&!w(hint_icon[3])->visible);
    on_chat("H\tc\t555\t#raid-night\tNight Shift\t\t0\t\n",b);
    auto open_kb=[&]{
        assert(open&&!settings&&!settings_help&&!kb);
        page=1;render(b);pad(kTriangle); // Chat routes Triangle to its keyboard, never settings help.
        assert(page==1&&!settings&&!settings_help&&kb);
        assert(w(kb_field)->visible&&w(kb_pages)->visible&&w(kb_hl)->visible);
    };
    sent[0]=0;open_kb();
    assert(w(kb_input)->visible&&!std::strcmp(w(kb_input)->text,"Message #raid-night")&&ends(w(kb_pages)->path,"kb_lower.png"));
    assert(w(kb_hl)->r.x==86&&w(kb_hl)->r.y==726&&w(kb_hl)->r.w==100&&w(kb_hl)->r.h==62&&ends(w(kb_hl)->path,"kb_hl_1.png"));
    assert(capturing&&w(dock)->visible&&!sent[0]); // the panel stays; the pad is the keyboard's now
    // Moving: D-pad right (+Cross types), left wraps, up/down change rows, stick one step per push.
    pad(0x80);assert(!std::strcmp(kb_text,"q")&&shows("q"));
    pad(0x4);assert(w(kb_hl)->r.x==86+108);pad(0x80);assert(!std::strcmp(kb_text,"qw"));
    pad(0x1);pad(0x1);assert(kb_col==10&&w(kb_hl)->r.x==86+1080); // wrapped to '#'
    pad(0x4);assert(kb_col==0);pad(0x1);assert(kb_col==10);
    pad(0,0.9f);pad(0,0.9f);assert(kb_col==0); // the stick: one step at once
    {const int c=kb_col;for(int i=0;i<23;i++)pad(0,0.9f); // held: a step at 300 ms, then every 6 frames
     assert(kb_col==(c+2)%11);pad(0,0);pad(0,0.9f);assert(kb_col==(c+3)%11);
     for(int i=0;i<19;i++)pad(0,0.97f);assert(kb_col==(c+4)%11); // pushed all the way: every 4
     for(int i=0;i<4;i++)pad(0,0.97f);assert(kb_col==(c+5)%11);pad(0,0);
     for(int i=0;i<6;i++)pad(0,-0.9f);pad(0,0);pad(0,0.9f);pad(0,0); // back where it was
     while(kb_col)pad(0x4);}
    pad(0,0);pad(0,-0.9f);assert(kb_col==10);pad(0,0);
    pad(0x2);assert(kb_row==0);pad(0x2);assert(kb_row==0); // no wrap up
    pad(0,0,0.9f);pad(0,0,0.9f);assert(kb_row==1);pad(0,0,0);pad(0,0,-0.9f);assert(kb_row==0);pad(0,0,0); // stick down is positive
    // Different key widths: from '#' (the 11th) down to the function row lands on Send (1.5 wide),
    // up again returns to the same column; from the 5th column, Space (3 wide).
    kb_row=1;kb_col=10;kb_x=key_center(1,10);
    pad(0x8);pad(0x8);pad(0x8);assert(kb_row==4&&kb_col==6&&ends(w(kb_hl)->path,"kb_hl_15.png")&&w(kb_hl)->r.x==86+108*9.5f&&w(kb_hl)->r.w==154);
    pad(0x2);assert(kb_row==3&&kb_col==10);
    kb_row=1;kb_col=4;kb_x=key_center(1,4);pad(0x8);pad(0x8);pad(0x8);
    assert(kb_row==4&&kb_col==2&&ends(w(kb_hl)->path,"kb_hl_3.png")&&w(kb_hl)->r.w==316&&w(kb_hl)->r.y==630+26+280);
    pad(0x1);assert(kb_col==1);pad(0x2);assert(kb_row==3&&kb_col==2); // from the @#: key (middle 2.25): the third column
    kb_row=4;kb_col=0;pad(0x1);assert(kb_col==6); // wraps along the function row
    kb_row=4;kb_col=0;kb_x=key_center(4,0);pad(0x2);assert(kb_row==3&&kb_col==0);
    pad(0x8);assert(kb_row==4&&kb_col==0);pad(0x8);assert(kb_row==4);
    // Typing letters and numbers; Shift is one-shot, twice is caps lock, a third time off.
    kb_text[0]=0;kb_len=kb_chars=kb_caret=0;
    key(1,0);key(0,0);key(0,10);assert(!std::strcmp(kb_text,"q1@")&&shows("q1@"));
    pad(0x1000);assert(kb_shift==1&&ends(w(kb_pages)->path,"kb_upper.png"));
    key(1,1);key(1,2);assert(!std::strcmp(kb_text,"q1@We")&&kb_shift==0&&ends(w(kb_pages)->path,"kb_lower.png"));
    pad(0x1000);pad(0x1000);assert(kb_shift==2&&ends(w(kb_pages)->path,"kb_caps.png"));
    key(1,3);key(1,4);key(0,1);assert(!std::strcmp(kb_text,"q1@WeRT2")&&kb_shift==2); // digits stay digits
    key(4,0);assert(kb_shift==0&&ends(w(kb_pages)->path,"kb_lower.png")); // the Shift key too
    key(4,0);key(1,5);assert(!std::strcmp(kb_text,"q1@WeRT2Y"));
    // The symbols page and back; Shift does nothing there.
    key(4,1);assert(kb_page==1&&ends(w(kb_pages)->path,"kb_symbols.png"));
    pad(0x1000);assert(kb_shift==0);
    key(3,9);key(3,10);key(1,0);key(2,10);key(0,3);
    assert(!std::strcmp(kb_text,"q1@WeRT2Y\xe2\x82\xac\xc2\xa3!^4"));
    key(4,1);assert(kb_page==0&&ends(w(kb_pages)->path,"kb_lower.png"));
    // Backspace (Square) and the caret (L1/R1) move by whole characters.
    pad(0x10);pad(0x10);pad(0x10);assert(!std::strcmp(kb_text,"q1@WeRT2Y\xe2\x82\xac\xc2\xa3")&&kb_chars==11);
    pad(0x400);assert(kb_caret==int(std::strlen("q1@WeRT2Y\xe2\x82\xac"))); // over the pound sign (2 bytes)
    pad(0x400);assert(kb_caret==int(std::strlen("q1@WeRT2Y")));            // over the euro (3 bytes)
    pad(0x10);assert(!std::strcmp(kb_text,"q1@WeRT2\xe2\x82\xac\xc2\xa3"));  // erased the Y before it
    pad(0x800);assert(kb_caret==int(std::strlen("q1@WeRT2\xe2\x82\xac")));
    pad(0x800);assert(kb_caret==kb_len);pad(0x800);assert(kb_caret==kb_len); // stays at the end
    for(int i=0;i<20;i++)pad(0x400);assert(kb_caret==0);pad(0x10);assert(kb_len>0&&kb_chars==10); // and at the start
    pad(0x20);assert(!std::strcmp(kb_text," q1@WeRT2\xe2\x82\xac\xc2\xa3")&&kb_caret==1); // Triangle: a space at the caret
    key(1,0);assert(!std::strncmp(kb_text," qq1@",5));
    // Select the whole thing empty again by erasing.
    for(int i=0;i<40;i++)pad(0x800);for(int i=0;i<40;i++)pad(0x10);
    assert(kb_len==0&&kb_chars==0&&!std::strcmp(w(kb_input)->text,"Message #raid-night"));
    // 2000 characters at most, multi-byte ones included.
    for(int i=0;i<2005;i++)key(2,0);
    assert(kb_chars==2000&&kb_len==2000);
    for(int i=0;i<2005;i++)pad(0x10);
    assert(kb_len==0);
    kb_page=1;for(int i=0;i<2005;i++)key(3,9);
    kb_page=0;
    assert(kb_chars==2000&&kb_len==6000);
    // A long text: the field shows the part around the caret, with an ellipsis at the cut end.
    // No caret character in the text: a bar over it, after the measured text before the caret.
    assert(!std::strstr(w(kb_input)->text,"|")&&!std::strncmp(w(kb_input)->text,"\xe2\x80\xa6",3)&&std::strlen(w(kb_input)->text)<400);
    assert(w(kb_bar)->r.x==kKbTextX+15.f*float(std::strlen(w(kb_input)->text))); // at the end
    for(int i=0;i<2000;i++)pad(0x400);
    assert(kb_caret==0&&std::strncmp(w(kb_input)->text,"\xe2\x80\xa6",3)&&ends(w(kb_input)->text,"\xe2\x80\xa6")&&w(kb_bar)->r.x==kKbTextX);
    for(int i=0;i<1000;i++)pad(0x800);
    assert(!std::strncmp(w(kb_input)->text,"\xe2\x80\xa6",3)&&ends(w(kb_input)->text,"\xe2\x80\xa6"));
    assert(w(kb_bar)->r.x>kKbTextX&&w(kb_bar)->r.x<kKbTextX+15.f*float(std::strlen(w(kb_input)->text)));
    assert(!std::strcmp(w(kb_measure)->text,"")||std::strlen(w(kb_measure)->text)<std::strlen(w(kb_input)->text));
    for(int i=0;i<2005;i++)pad(0x800);for(int i=0;i<2005;i++)pad(0x10);assert(kb_len==0);
    // Send with R2: the exact text goes to send_text; the keyboard closes and the draft is gone.
    const char* long_text="Hello w\xc3\xb6rld \xe2\x82\xac 5! This one is longer than the 48 bytes of a command, with \"quotes\" and \\ in it.";
    for(const char* c=long_text;*c;){int n;const unsigned cp=cp_at(long_text,int(c-long_text),&n);(void)cp;char one[8];std::snprintf(one,sizeof one,"%.*s",n,c);kb_type(one);c+=n;}
    render_kb(b);
    sent_texts=0;pad(0x2000);
    assert(sent_texts==1&&!std::strcmp(sent_text,long_text)&&std::strlen(sent_text)>48);
    assert(!std::strcmp(sent_channel,"555")); // the chat it was opened on
    assert(!kb&&!w(kb_field)->visible&&!w(kb_input)->visible&&!w(kb_pages)->visible&&!w(kb_hl)->visible&&kb_len==0);
    assert(capturing&&w(dock)->visible);
    open_kb();assert(!std::strcmp(w(kb_input)->text,"Message #raid-night"));
    pad(0x2000);assert(sent_texts==1&&kb); // nothing typed: nothing sent, still open
    // Send through its key (Cross on Send) also works.
    key(1,0);key(4,6);assert(sent_texts==2&&!std::strcmp(sent_text,"q")&&!kb);
    // Circle closes the keyboard and keeps the draft; reopening shows it.
    open_kb();key(1,0);key(1,1);pad(0x40);
    assert(!kb&&!w(kb_field)->visible&&capturing&&w(dock)->visible&&kb_len==2);
    open_kb();assert(shows("qw"));
    // Options taps do nothing while typing; Cross with no key moves nothing else.
    pad(0x100);assert(kb&&!settings&&w(kb_field)->visible);
    // The gesture (holding Options) closes the keyboard with the panel; the draft stays.
    on_gesture(oui::Gesture::Chord,b);
    assert(!kb&&!capturing&&!w(kb_field)->visible&&!w(dock)->visible&&kb_len==2);
    on_gesture(oui::Gesture::Chord,b);open_kb();assert(shows("qw"));
    // The core quits: the keyboard goes with the panel.
    on_text("3|x|o|0||0||||||",b);
    assert(!kb&&!capturing&&!w(kb_field)->visible&&!w(kb_hl)->visible);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    // No beat for 10 s: inert too.
    on_gesture(oui::Gesture::Chord,b);open_kb();
    on_tick(10000,b);on_tick(10000+60*10+1,b);
    assert(!kb&&!capturing&&!w(kb_field)->visible);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    // The call ends while typing in a chat: the keyboard stays (it types in that chat, not the call).
    on_gesture(oui::Gesture::Chord,b);open_kb();
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    assert(kb&&w(kb_field)->visible&&capturing&&kb_len==2);
    pad(0x40);assert(!kb&&kb_len==2);
    on_gesture(oui::Gesture::Chord,b);
    on_text("3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
    // In settings, Triangle opens help; Circle restores rows before leaving settings.
    on_gesture(oui::Gesture::Chord,b);
    assert(open&&page==0&&!settings&&!settings_help&&!kb);
    pad(kOptionsButton);
    assert(settings&&!settings_help&&tab==0&&row==0&&w(set_focus)->visible);
    assert(selected_help()&&shows("Help")&&w(hint_icon[2])->visible);
    pad(kTriangle);
    assert(open&&settings&&settings_help&&!kb&&!expanded);
    assert(shows("Microphone volume")&&!w(set_focus)->visible&&!w(set_bg[0])->visible);
    assert(!w(kb_field)->visible&&!w(hint_icon[2])->visible&&!w(hint_icon[3])->visible);
    pad(kCircle);
    assert(open&&settings&&!settings_help&&!kb&&tab==0&&row==0);
    assert(w(set_focus)->visible&&w(set_bg[0])->visible&&w(hint_icon[2])->visible);
    pad(kCircle);
    assert(open&&capturing&&page==0&&!settings&&!settings_help&&!kb&&w(tile[0])->visible);
    open_kb(); // Chat opens its keyboard; the draft is still "qw".
    assert(shows("qw"));pad(0x40);
    // Another chat than the call's (a mention's Open chat): Square goes back, its hint at the header's right.
    on_chat("H\tc\t556\t#other\tSomewhere\t\t0\t901\t1\n",b);page=1;render(b);
    assert(w(hint_icon[3])->visible&&!std::strcmp(w(hint_text[3])->text,"Call chat")&&ends(w(hint_icon[3])->path,"glyph_square.png"));
    assert(w(hint_icon[3])->r.y==w(hint_icon[0])->r.y&&w(hint_icon[3])->r.x>w(hint_text[0])->r.x); // in the hint row, after Type
    for(int i=0;i<4;i++)for(int j=0;j<4;j++)if(i!=j) // the four hints do not overlap
        assert(w(hint_text[i])->r.x+w(hint_text[i])->r.w<=w(hint_icon[j])->r.x||w(hint_icon[j])->r.x+w(hint_icon[j])->r.w<=w(hint_icon[i])->r.x||w(hint_icon[j])->r.x<w(hint_icon[i])->r.x);
    assert(w(hint_text[1])->r.x+w(hint_text[1])->r.w<=kDockX+kDockW-37+1); // Close still inside the panel
    sent[0]=0;pad(0x10);assert(!std::strcmp(sent,"chat back")&&!w(hint_icon[3])->visible);
    on_chat("H\tc\t555\t#raid-night\tNight Shift\t\t0\t\t2\n",b);assert(!w(hint_icon[3])->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!kb&&!capturing);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);

    // ---- the tabs, Chat and Mentions ----
    const char* kCall="3|c|o|1||0|Raid Night|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t";
    std::uint64_t frame=20000;
    on_tick(frame,b);on_text(kCall,b); // (a quiet stretch: the core's beat is stale after the long jump)
    auto step=[&](int n){frame+=std::uint64_t(n);on_tick(frame,b);on_text(kCall,b);};
    auto padx=[&](std::uint32_t d){on_pad(d,0,0,b);for(int i=0;i<kSlide;i++)on_tick(++frame,b);}; // a switch: its page shows after a frame, the highlight slides 8
    char feedbuf[9000];
    auto chat_feed=[&](const char* head,const char* body){std::snprintf(feedbuf,sizeof feedbuf,"%s%s",head,body);on_chat(feedbuf,b);};
    const char* kHead="H\tc\t555\t#raid-night\tNight Shift\t\t0\t\n";
    const char* kConvo="M\t1\t11_ab\tMira\t6:14 PM\t0\tboss at 9, bring fire res\n"
                       "M\t2\t\tTheo\t6:15 PM\t0\twho has the key?\n"
                       "M\t3\t13_cd\tAna\t6:16 PM\t0\tme, omw\n"
                       "M\t4\t14_ef\tKenji\t6:17 PM\t1\tyou coming?\n"
                       "M\t5\t14_ef\tKenji\t6:18 PM\t0\twhere are you\n"
                       "M\t6\t\tMira\t6:19 PM\t0\tlast one\n";
    const char* kMentions="N\t901\t555\tNight Shift \xc2\xb7 #raid-night\t14_ef\tKenji\t2m\tyou coming?\n"
                          "N\t902\t777\tDirect message\t\tTheo\t14m\tcan you stream it later?\n"
                          "N\t903\t557\tSpeedrun Lab \xc2\xb7 #routes\t11_ab\tSam\t1h\tcheck this skip\n"
                          "N\t904\t558\tCo-op Club \xc2\xb7 #general\t\tNova\t3h\tgg last night\n"
                          "N\t905\t559\tCo-op Club \xc2\xb7 #general\t\tMiro\t5h\tolder one\n";
    auto strip_on=[&]{return w(tabs_bg)->visible&&w(page_word[0])->visible&&w(page_word[1])->visible&&w(page_word[2])->visible&&w(page_word[3])->visible;};
    chat_feed(kHead,kConvo);
    // The tab strip is on the panel (not on the settings); the card and a closed panel show none of it.
    assert(!strip_on()&&!w(head_title)->visible);
    on_gesture(oui::Gesture::Chord,b);
    assert(strip_on()&&page==0&&shows("Call")&&shows("Chat")&&shows("Mentions")&&shows("Voice")&&w(tab_on)->r.x==1347+3);
    assert(w(tab_on)->r.w==kSegW-6&&w(page_word[3])->r.x==1347+3*kSegW&&w(page_word[3])->r.x+w(page_word[3])->r.w<=kRowX+kRowW+0.01f);
    // The timer: a fixed box as wide as its format's widest text (probe measured two frames on),
    // right-aligned, ending at the cards' edge; the seconds change nothing; both on one baseline.
    assert(w(title)->valign==1&&w(timer)->valign==1&&w(timer)->r.y==kTitleY+12&&w(title)->r.y==kTitleY);
    assert(!std::strcmp(w(timer_probe)->text,"8:88")&&w(timer)->r.x+w(timer)->r.w==kRowX+kRowW+7);
    for(int i=0;i<3;i++)on_tick(++frame,b); // the probe is read two frames after the panel opened
    assert(w(timer)->r.w==15*4+8&&w(oui::app::clock)->r.x==w(timer)->r.x-34); // 15 px a byte in this fake
    {const float tx=w(timer)->r.x,cx=w(oui::app::clock)->r.x,cy=w(oui::app::clock)->r.y;
     on_text("3|c|o|1||0|Raid Night|1:01|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b);
     assert(!std::strcmp(w(timer)->text,"1:01")&&w(timer)->r.x==tx&&w(oui::app::clock)->r.x==cx&&w(oui::app::clock)->r.y==cy);
     on_text("3|c|o|1||0|Raid Night|10:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~11_ab~Mira~t",b); // a new format
     assert(!std::strcmp(w(timer_probe)->text,"88:88"));
     for(int i=0;i<3;i++)on_tick(++frame,b);
     assert(w(timer)->r.w==15*5+8&&w(timer)->r.x+w(timer)->r.w==kRowX+kRowW+7&&w(oui::app::clock)->r.x<cx);
     assert(cy>kTitleY&&cy+26<kTitleY+12+kTitleH); // the clock inside the title line
     on_text(kCall,b);for(int i=0;i<3;i++)on_tick(++frame,b);assert(w(timer)->r.x==tx);}
    // A tab switch: the page's rows show a frame later; the highlight slides over 8 frames.
    on_pad(0x800,0,0,b);assert(page==1&&!w(head_title)->visible&&w(tab_on)->r.x==1347+3);
    {const float ry=w(rule)->r.y,mh=w(dock_mid)->r.h; // the panel is already the new page's size
     for(int i=0;i<kSlide;i++)on_tick(++frame,b);assert(w(rule)->r.y==ry&&w(dock_mid)->r.h==mh&&w(head_title)->visible);
     on_pad(0x400,0,0,b);for(int i=0;i<kSlide;i++)on_tick(++frame,b);on_pad(0x800,0,0,b);assert(!w(head_title)->visible);}
    on_tick(++frame,b);assert(!w(head_title)->visible&&w(tab_on)->r.x>1347+3&&w(tab_on)->r.x<1347+3+kSegW);
    on_tick(++frame,b);assert(w(head_title)->visible);
    for(int i=0;i<6;i++)on_tick(++frame,b);assert(w(tab_on)->r.x==1347+3+kSegW);
    on_pad(0x400,0,0,b);on_pad(0x800,0,0,b);assert(page==1&&!w(head_title)->visible); // fast: the last one shows
    for(int i=0;i<kSlide;i++)on_tick(++frame,b);assert(w(head_title)->visible&&w(tab_on)->r.x==1347+3+kSegW);
    on_pad(0x400,0,0,b);for(int i=0;i<kSlide;i++)on_tick(++frame,b);assert(page==0&&w(tile[0])->visible);
    assert(!w(head_title)->visible&&!w(mrow[0].bg)->visible&&w(tile[0])->visible&&shows("Raid Night"));
    // L1/R1 switch (wrapping); a held button's repeats do not.
    padx(0x800);assert(page==1&&w(tab_on)->r.x==1347+3+kSegW&&w(head_title)->visible&&!w(tile[0])->visible&&!w(row_bg[0])->visible);
    step(40);padx(0x800);assert(page==2&&w(tab_on)->r.x==1347+3+2*kSegW);
    step(40);padx(0x800);assert(page==3&&w(tab_on)->r.x==1347+3+3*kSegW); // Voice, the fourth
    for(int p=4;p<kPages;p++){step(40);padx(0x800);assert(page==p&&w(tab_on)->r.x==1347+3+p*kSegW);} // ovl35's tabs
    step(40);padx(0x800);assert(page==0&&w(tile[0])->visible);
    step(40);padx(0x400);assert(page==kPages-1); // L1 from Call wraps to the last tab
    for(int p=kPages-2;p>=1;p--){step(40);padx(0x400);assert(page==p);}
    step(40);padx(0x400);step(0);assert(page==0);
    // Held R1: the press switches once; the engine's repeats (kPadRepeat) do not.
    step(40);padx(0x800);assert(page==1);
    for(int i=0;i<8;i++){step(4);padx(0x800|kPadRepeat);}
    assert(page==1);
    padx(0x800);assert(page==2); // quick new presses always switch (no gate)
    for(int p=3;p<kPages;p++){padx(0x800);assert(page==p);}
    padx(0x800);assert(page==0);
    padx(0x4|kPadRepeat);assert(page==0&&focus==1);padx(0x1);assert(focus==0); // repeats still move the focus
    padx(0x2|kPadRepeat);assert(focus==kTiles);padx(0x8);assert(focus==0); // ovl37: up to Mira, down to the tiles
    // Not while the settings are open: L1/R1 are the settings' tabs there.
    step(40);padx(0x100);assert(settings&&!strip_on());
    padx(0x800);assert(page==0&&tab==1);padx(0x40);assert(!settings&&page==0&&strip_on()&&tab==1);
    // Options on another page opens the settings too, and Circle comes back to it.
    step(40);padx(0x800);assert(page==1);padx(0x100);assert(settings&&!w(head_title)->visible&&!w(mrow[0].bg)->visible);
    padx(0x40);assert(!settings&&page==1&&w(head_title)->visible);
    step(40);padx(0x400);assert(page==0);

    // Chat: header, four messages (the newest at the bottom), @you on the one that mentions us.
    step(40);padx(0x800);assert(page==1);
    assert(!std::strcmp(w(head_title)->text,"#raid-night")&&!std::strcmp(w(head_sub)->text,"Night Shift"));
    assert(ends(w(head_icon)->path,"hash_icon.png")&&w(head_icon)->visible);
    assert(chat.n==6&&scroll==0);
    assert(!std::strcmp(w(mrow[0].name)->text,"Ana")&&!std::strcmp(w(mrow[3].name)->text,"Mira"));
    assert(!std::strcmp(w(mrow[2].name)->text,"Kenji")&&!std::strcmp(w(mrow[2].time)->text,"6:18 PM")&&!std::strcmp(w(mrow[2].text)->text,"where are you"));
    for(int i=0;i<kMsgRows;i++)assert(w(mrow[i].bg)->visible&&w(mrow[i].avatar)->visible&&w(mrow[i].name)->visible&&!w(mrow[i].loc)->visible&&w(mrow[i].chip)->visible==(i==1));
    assert(ends(w(mrow[0].avatar)->path,"/av/13_cd.png")&&ends(w(mrow[1].avatar)->path,"/av/14_ef.png")&&ends(w(mrow[3].avatar)->path,"avatar_none.png"));
    assert(!w(men_focus)->visible&&!w(empty_text)->visible);
    assert(w(in_field)->visible&&!std::strcmp(w(in_text)->text,"Message #raid-night")&&w(in_kb)->visible);
    assert(!std::strcmp(w(hint_text[0])->text,"Type")&&!std::strcmp(w(hint_text[2])->text,"Tabs")&&!std::strcmp(w(hint_text[1])->text,"Close"));
    assert(ends(w(hint_icon[0])->path,"glyph_triangle.png")&&ends(w(hint_icon[2])->path,"chip_l1r1.png")&&!w(hint_icon[3])->visible);
    assert(w(dock_end)->r.y+40==kInputY+kInputH+32+28+70&&w(rule)->r.y==kInputY+kInputH+32);
    // Scrolling: up shows older, down newer, never past the fetched ones.
    padx(0x2);assert(scroll==1&&!std::strcmp(w(mrow[3].name)->text,"Kenji")&&!std::strcmp(w(mrow[0].name)->text,"Theo"));
    padx(0x2);assert(scroll==2&&!std::strcmp(w(mrow[0].name)->text,"Mira")&&!std::strcmp(w(mrow[0].text)->text,"boss at 9, bring fire res"));
    padx(0x2);assert(scroll==2);
    assert(!w(mrow[0].chip)->visible&&w(mrow[3].chip)->visible&&ends(w(mrow[3].bg)->path,"msg_row_me.png")&&ends(w(mrow[0].bg)->path,"msg_row.png"));
    assert(w(mrow[3].text)->r.x==1347+112+72&&w(mrow[1].text)->r.x==1347+112); // the chip's room
    // A new message arriving while scrolled keeps the view where it was; at the end it follows.
    chat_feed(kHead,(std::string(kConvo)+"M\t7\t\tTheo\t6:20 PM\t0\tnew one\n").c_str());
    assert(scroll==3&&!std::strcmp(w(mrow[0].name)->text,"Mira")&&chat.n==7);
    padx(0x8);padx(0x8);padx(0x8);assert(scroll==0&&!std::strcmp(w(mrow[3].text)->text,"new one"));
    padx(0x8);assert(scroll==0);
    // Only the Chat page reacts to the D-pad that way: the call page's tiles did not move.
    assert(focus==0);

    // A DM: the header is the person (their avatar), "Direct message" under it.
    chat_feed("H\td\t777\tTheo\tDirect message\t14_ef\t0\t\n","M\t1\t\tTheo\t6:15 PM\t0\thi\n");
    assert(!std::strcmp(w(head_title)->text,"Theo")&&!std::strcmp(w(head_sub)->text,"Direct message")&&ends(w(head_icon)->path,"/av/14_ef.png"));
    assert(!std::strcmp(w(in_text)->text,"Message Theo")&&scroll==0); // another chat: the view starts at its end
    chat_feed("H\td\t777\tTheo\tDirect message\t\t0\t\n","M\t1\t\tTheo\t6:15 PM\t0\thi\n");
    assert(ends(w(head_icon)->path,"hash_icon.png")); // no picture yet

    // Empty states, short.
    chat_feed(kHead,"");
    assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"No messages yet")&&!w(mrow[0].bg)->visible&&w(in_field)->visible);
    chat_feed("H\t-\t\t\t\t\t0\t\n","");
    assert(!std::strcmp(w(head_title)->text,"No chat")&&!std::strcmp(w(head_sub)->text,"Open one in Dcord")&&!w(in_field)->visible&&!w(empty_text)->visible);
    assert(!w(hint_icon[0])->visible&&w(hint_icon[1])->visible&&w(hint_icon[2])->visible); // nothing to type in
    sent_texts=0;padx(0x20);assert(!kb);
    assert(w(dock_end)->r.y<400); // a short panel
    chat_feed(kHead,kConvo);

    // Triangle opens the keyboard for THIS chat; R2 sends to its channel.
    kb_text[0]=0;kb_len=kb_chars=kb_caret=0; // (the draft of the tests before)
    padx(0x20);assert(kb&&w(kb_field)->visible&&!std::strcmp(w(kb_input)->text,"Message #raid-night")&&!std::strcmp(kb_channel,"555"));
    key(1,0);key(1,1);assert(!std::strcmp(kb_text,"qw"));
    sent_texts=0;kb_text[0]=0;kb_len=kb_chars=kb_caret=0;
    key(1,2);key(1,3);
    pad(0x2000);assert(sent_texts==1&&!std::strcmp(sent_text,"er")&&!std::strcmp(sent_channel,"555")&&!kb);
    // The call page has no keyboard (the Chat tab types in the call's chat).
    step(40);padx(0x400);assert(page==0);
    step(40);padx(0x20);assert(!kb);
    // A channel's chat while not in a call: the chat is sent to its channel, the call page cannot type.
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    assert(page==0);
    padx(0x20);assert(!kb);
    frame+=40;on_tick(frame,b);padx(0x800);assert(page==1&&w(in_field)->visible);
    padx(0x20);assert(kb&&!std::strcmp(kb_channel,"555"));
    key(1,0);pad(0x2000);assert(sent_texts==2&&!std::strcmp(sent_channel,"555")&&!kb);
    // The call ending does not close a chat's keyboard.
    on_text(kCall,b);padx(0x20);assert(kb);on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);assert(kb);pad(0x40);
    on_text(kCall,b);
    step(40);padx(0x400);assert(page==0);
    pad(0x40); // (the panel is on the call page; Circle closes it: it opens again below)
    assert(!open);on_gesture(oui::Gesture::Chord,b);

    // Mentions: rows (place, person, text, age), the first selected; the badge counts them.
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t3\t\n",std::string(kMentions).c_str());
    assert(chat.unseen==3&&page==0&&w(tab_badge)->visible&&!std::strcmp(w(tab_count)->text,"3")); // on Call: the badge shows
    step(40);padx(0x800);assert(page==1&&w(tab_badge)->visible); // and on Chat
    sent[0]=0;step(40);padx(0x800);step(0);
    assert(page==2&&!std::strcmp(sent,"seen")&&chat.unseen==0&&!w(tab_badge)->visible&&!w(tab_count)->visible);
    assert(w(mrow[0].loc)->visible&&!std::strcmp(w(mrow[0].loc)->text,"Night Shift \xc2\xb7 #raid-night")&&!std::strcmp(w(mrow[0].name)->text,"Kenji"));
    assert(!std::strcmp(w(mrow[0].time)->text,"2m")&&!std::strcmp(w(mrow[0].text)->text,"you coming?"));
    assert(!std::strcmp(w(mrow[1].loc)->text,"Direct message")&&!std::strcmp(w(mrow[1].name)->text,"Theo")&&!std::strcmp(w(mrow[3].time)->text,"3h"));
    assert(!w(mrow[0].chip)->visible&&!w(head_title)->visible&&!w(in_field)->visible&&!w(empty_text)->visible);
    assert(ends(w(mrow[0].bg)->path,"men_row.png")&&w(mrow[0].bg)->r.h==172&&w(mrow[1].bg)->r.y==124+182);
    assert(w(men_focus)->visible&&w(men_focus)->r.y==124);
    assert(!std::strcmp(w(hint_text[0])->text,"Open")&&ends(w(hint_icon[0])->path,"glyph_cross.png")&&!std::strcmp(w(hint_text[2])->text,"Tabs"));
    assert(w(rule)->r.y==124+182*3+172+32);
    // Up and down select (no wrap); only four rows show, the list follows the selection.
    padx(0x2);assert(men_sel==0);
    padx(0x8);assert(men_sel==1&&w(men_focus)->r.y==124+182);
    padx(0x8);padx(0x8);assert(men_sel==3&&w(men_focus)->r.y==124+182*3);
    padx(0x8);assert(men_sel==4&&men_top==1&&!std::strcmp(w(mrow[0].name)->text,"Theo")&&!std::strcmp(w(mrow[3].name)->text,"Miro")&&w(men_focus)->r.y==124+182*3);
    padx(0x8);assert(men_sel==4);
    padx(0x2);padx(0x2);padx(0x2);padx(0x2);assert(men_sel==0&&men_top==0);
    // A new feed keeps the selection on the same mention, even when it moved.
    padx(0x8);padx(0x8);assert(men_sel==2);
    chat_feed(kHead,(std::string("")+"N\t950\t560\tNew Server \xc2\xb7 #new\t\tZed\tnow\tfresh\n"+kMentions).c_str());
    assert(men_sel==3&&!std::strcmp(men_id,"903")&&!std::strcmp(w(mrow[0].name)->text,"Zed")&&!std::strcmp(w(mrow[0].time)->text,"now"));
    // A new mention while the tab is open is read at once (the core is told).
    sent[0]=0;
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t1\t1\t\n",(std::string("")+"N\t950\t560\tNew Server \xc2\xb7 #new\t\tZed\tnow\tfresh\n"+kMentions).c_str());
    assert(!std::strcmp(sent,"seen")&&chat.unseen==0);
    // Cross: Open chat. The command names the channel and the message; the Chat tab waits for it.
    padx(0x2);padx(0x2);padx(0x2);assert(men_sel==0);
    padx(0x8);padx(0x8);assert(men_sel==2);
    sent[0]=0;padx(0x80);
    assert(!std::strcmp(sent,"chat 777 902")&&page==1);
    assert(pend_chan[0]&&!std::strcmp(w(head_title)->text,"Theo")&&!std::strcmp(w(head_sub)->text,"Direct message")); // a DM: the person
    assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"Loading\xe2\x80\xa6")&&!w(in_field)->visible&&!w(mrow[0].bg)->visible);
    sent_texts=0;padx(0x20);assert(!kb); // not while it loads
    const std::string men2=std::string("N\t950\t560\tNew Server \xc2\xb7 #new\t\tZed\tnow\tfresh\n")+kMentions; // (every feed carries the mentions)
    // It arrives: the chat is that channel's, the mentioned message in view (and marked).
    chat_feed("H\td\t777\tTheo\tDirect message\t14_ef\t0\t902\n",("M\t900\t\tTheo\t5:00 PM\t0\tfirst\nM\t901\t\tYou\t5:01 PM\t0\tmine\nM\t902\t\tTheo\t5:02 PM\t1\tcan you stream it later?\nM\t903\t\tTheo\t5:03 PM\t0\tafter\n"+men2).c_str());
    assert(!pend_chan[0]&&!w(empty_text)->visible&&w(in_field)->visible&&!std::strcmp(w(head_title)->text,"Theo"));
    assert(w(mrow[2].chip)->visible&&!std::strcmp(w(mrow[2].text)->text,"can you stream it later?"));
    // The choice holds: another feed of the same chat keeps it; the same focus does not scroll again.
    padx(0x2);assert(scroll==0); // four messages: nothing to scroll
    chat_feed("H\td\t777\tTheo\tDirect message\t14_ef\t0\t902\n",("M\t900\t\tTheo\t5:00 PM\t0\tfirst\nM\t901\t\tYou\t5:01 PM\t0\tmine\nM\t902\t\tTheo\t5:02 PM\t1\tcan you stream it later?\nM\t903\t\tTheo\t5:03 PM\t0\tafter\n"+men2).c_str());
    assert(scroll==0);
    // Back to Mentions and open a channel one whose messages are many: the mentioned one is third of four.
    step(40);padx(0x400);assert(page==0);do{step(40);padx(0x400);}while(page!=2); // L1 wraps round to Mentions
    assert(men_sel==2);
    {std::string many="";for(int i=1;i<=20;i++){char one[96];std::snprintf(one,sizeof one,"M\t%d\t\tP%d\t5:%02d PM\t0\tmessage %d\n",100+i,i,i,i);many+=one;}
     sent[0]=0;padx(0x2);assert(men_sel==1);padx(0x80);assert(!std::strcmp(sent,"chat 555 901")&&pend_chan[0]);
     chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t0\t110\n",(many+men2).c_str());
     // the focus message (110, index 9) with one after it below: the last row is index 10
     assert(scroll==9&&!std::strcmp(w(mrow[3].text)->text,"message 11")&&!std::strcmp(w(mrow[2].text)->text,"message 10"));
     padx(0x2);assert(scroll==10);
     chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t0\t110\n",(many+men2).c_str());assert(scroll==10);} // the same focus does not pull it back
    // Open chat with the Chat tab not answering: after a few seconds it shows what the core has.
    do{step(40);padx(0x400);}while(page!=2);padx(0x80);assert(pend_chan[0]&&page==1);
    chat_feed("H\tc\t556\t#other\tSomewhere\t\t0\t\n",men2.c_str()); // the core still has another chat
    assert(!std::strcmp(w(empty_text)->text,"Loading\xe2\x80\xa6")&&!std::strcmp(w(head_title)->text,"#raid-night"));
    step(60*4+1);assert(!pend_chan[0]&&!std::strcmp(w(empty_text)->text,"No messages yet")&&!std::strcmp(w(head_title)->text,"#other"));
    // An oversized command is not sent (cmd.bin holds 47 bytes).
    padx(0x400);do{step(40);padx(0x400);}while(page!=2);
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t0\t\n","N\t12345678901234567890123\t12345678901234567890123\tX\t\tA\t1m\tt\n");
    sent[0]=0;padx(0x80);assert(!sent[0]&&page==2);
    // No mentions.
    chat_feed(kHead,"");
    assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"No mentions")&&!w(mrow[0].bg)->visible&&!w(men_focus)->visible);
    assert(!w(hint_icon[0])->visible&&w(hint_icon[1])->visible);
    sent[0]=0;padx(0x80);padx(0x8);assert(!sent[0]);
    // The badge's top: 9+.
    chat_feed("H\tc\t555\t#raid-night\tNight Shift\t\t12\t\n","");
    assert(!w(tab_badge)->visible); // read as it comes in, on the tab
    step(40);padx(0x400);assert(page==1);chat.unseen=12;render(b);assert(w(tab_badge)->visible&&!std::strcmp(w(tab_count)->text,"9+"));

    // A feed that is not one, or is damaged, changes nothing and breaks nothing.
    step(40);padx(0x800);step(40);padx(0x400);
    chat_feed(kHead,kConvo);
    const int was=chat.n;
    on_chat(nullptr,b);on_chat("",b);on_chat("M\t1\ta\tb\tc\t0\ttext\n",b);on_chat("3|c|o|1||0|Raid Night",b);on_chat("H",b);on_chat("Hx\t1",b);
    assert(chat.n==was&&!std::strcmp(chat.title,"#raid-night"));
    on_chat("H\tz\t\n",b);assert(chat.kind=='-'&&chat.n==0); // a header alone: an unknown kind is no chat
    on_chat("H\tc\t5\tT\tS\ti\tnot a number\tf\nM\n\n\tM\t\nM\tonly id\nX\t1\t2\nN\n",b);assert(chat.kind=='c'&&chat.unseen==0&&chat.n==1&&!std::strcmp(chat.msgs[0].id,"only id"));
    {std::string many="H\tc\t5\tT\tS\ti\t0\t\n";for(int i=0;i<40;i++)many+="M\t"+std::to_string(i)+"\ta\tb\tc\t0\ttext\n";
     for(int i=0;i<30;i++)many+="N\t"+std::to_string(i)+"\t5\tp\ta\tn\t1m\ttext\n";
     std::vector<char> big(many.begin(),many.end());big.push_back(0);on_chat(big.data(),b);
     assert(chat.n==kMsgMax&&chat.nmen==kMenMax);}
    {std::string wide="H\tc\t"+std::string(100,'7')+"\t"+std::string(200,'T')+"\t"+std::string(100,'S')+"\t"+std::string(100,'I')+"\t5\t"+std::string(50,'F')+"\nM\t"+std::string(100,'1')+"\t\t"+std::string(150,'n')+"\t"+std::string(150,'t')+"\t1\t"+std::string(2000,'x')+"\n";
     on_chat(wide.c_str(),b);
     assert(std::strlen(chat.chan)<24&&std::strlen(chat.title)<72&&chat.unseen==5&&chat.n==1&&std::strlen(chat.msgs[0].text)<140);
     assert(std::strlen(chat.msgs[0].id)<24&&std::strlen(chat.msgs[0].name)<40&&std::strlen(chat.msgs[0].time)<12);}
    {std::string wide="H\tc\t"+std::string(3000,'7')+"\t5\n";on_chat(wide.c_str(),b); // a header longer than a line: cut, kept
     assert(chat.kind=='c'&&std::strlen(chat.chan)<24&&chat.unseen==0);}
    {std::string wide="H\tc\t1\tT\tS\ti\t0\t\n";for(int i=0;i<30;i++)wide+="M\t"+std::to_string(i)+"\ta\tb\tc\t0\t"+std::string(300,'y')+"\n";
     on_chat(wide.c_str(),b);assert(chat.n==kMsgMax&&std::strlen(chat.msgs[0].text)<140);}
    {std::string wide="H\tc\t1\tT\tS\ti\t0\t\n";for(int i=0;i<10;i++)wide+="M\t"+std::to_string(i)+"\ta\tb\tc\t0\t\xf0\x9f\x98\x80 \xe2\x82\xac\xc3\xa9\n";
     on_chat(wide.c_str(),b);step(40);padx(0x800);assert(page==2);step(40);padx(0x400);}
    on_chat("H\t-\t\t\t\t\t0\t\n",b);

    // The Voice tab (lists.bin): the server's voice channels, the servers, the friends in a call.
    {on_text(kCall,b);
     if(!open)on_gesture(oui::Gesture::Chord,b);
     sent[0]=0;
     while(page!=3){step(40);padx(0x800);}
     assert(!lists_ok&&!std::strcmp(sent,"lists")); // nothing came yet: asked for once
     assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"Loading\xe2\x80\xa6")&&!w(hint_icon[0])->visible);
     sent[0]=0;padx(kCross);assert(!sent[0]); // nothing to join while loading
     const std::string kLists=std::string("L\t1\t1\t111\t222\tok\n")+
         "V\t222\t2\t10\t64000\tGeneral\tMira, Theo\n"
         "V\t223\t0\t0\t64000\tRaid night\t\n"
         "V\t224\t1\t0\t64000\tAFK\tSam\n"
         "V\t225\t0\t5\t64000\tStream room\t\n"
         "V\t226\t3\t0\t96000\tOverflow\tA, B, C\n"
         "G\t111\t\t3\tNight Shift\n"
         "G\t112\t\t0\tCo-op Club\n"
         "F\t900\t111\t222\t900_ab\tMira\tNight Shift \xc2\xb7 General\n"
         "F\t901\t0\t777\t\tTheo\tDirect call\n";
     auto lists_feed=[&](const std::string& f){on_lists(f.c_str(),b);};
     lists_feed(kLists);
     assert(lists_ok&&vlists.nv==5&&vlists.ng==2&&vlists.nf==2&&page==3&&vmode==0);
     // The header names the server; four rows, the first one is ours (the coral row), the cursor on it.
     assert(shows("Night Shift")&&shows("1 of 5 \xc2\xb7 Triangle: who is in")&&w(head_icon)->visible&&ends(w(head_icon)->path,"headphones.png"));
     assert(shows("General")&&shows("Mira, Theo")&&shows("In call")&&shows("Raid night")&&shows("Empty \xc2\xb7 Cross joins")&&shows("Stream room"));
     assert(!std::strcmp(w(mrow[1].time)->text,"0")); // an empty channel says so: 0 people
     assert(!shows("Overflow")&&ends(w(mrow[0].bg)->path,"msg_row_me.png")&&ends(w(mrow[1].bg)->path,"msg_row.png"));
     assert(!std::strcmp(w(mrow[2].time)->text,"1")&&!std::strcmp(w(mrow[3].time)->text,"0/5")); // people, people/limit
     assert(w(men_focus)->visible&&w(men_focus)->r.y==kChatY&&w(men_focus)->r.h==kChatH&&!w(mrow[0].chip)->visible&&!w(in_field)->visible);
     for(int i=0;i<kMsgRows;i++)assert(w(mrow[i].bg)->visible&&w(mrow[i].avatar)->visible&&!w(mrow[i].loc)->visible);
     // Hints: Join, Close, Tabs, and Square's next list.
     assert(w(hint_icon[0])->visible&&!std::strcmp(w(hint_text[0])->text,"Join")&&w(hint_icon[3])->visible&&!std::strcmp(w(hint_text[3])->text,"Servers"));
     // Cross on the channel we are in: nothing to do.
     sent[0]=0;padx(kCross);assert(!sent[0]);
     // Down past the fourth row scrolls: the window follows the cursor.
     padx(kDown);padx(kDown);padx(kDown);padx(kDown);padx(kDown); // the last stays the last
     assert(vsel[0]==4&&vtop[0]==1&&shows("Overflow")&&shows("A, B, C")&&!shows("General")&&w(men_focus)->r.y==kChatY+kChatStep*3);
     // Join: the core gets "join <guild> <channel>"; the row says Joining until the feed has us there.
     padx(kCross);assert(!std::strcmp(sent,"join 111 226")&&!std::strcmp(vpend,"226")&&shows("Joining\xe2\x80\xa6"));
     std::string moved=kLists;moved.replace(moved.find("\t222\tok"),7,"\t226\tok");
     lists_feed(moved);assert(!vpend[0]&&vsel[0]==4&&!std::strcmp(w(mrow[3].time)->text,"In call"));
     // A failure: the core went back; the header says why, the selection stays put (kept by id).
     padx(kUp);padx(kUp);padx(kUp);assert(vsel[0]==1&&vtop[0]==1);
     padx(kCross);assert(!std::strcmp(sent,"join 111 223")&&!std::strcmp(vpend,"223"));
     std::string failed=moved;failed.replace(failed.find("\tok\n"),4,"\terror:This channel is full.\n");
     failed.replace(failed.find("V\t223"),std::string("V\t223\t0\t0\t64000\tRaid night\t\n").size(),""); // and the room list changed
     failed+="V\t223\t0\t0\t64000\tRaid night\t\n"; // now last
     lists_feed(failed);
     assert(!vpend[0]&&shows("Couldn't join: This channel is full.")&&vsel[0]==4&&!std::strcmp(vsel_id[0],"223"));
     lists_feed(moved);assert(vsel[0]==1&&shows("2 of 5 \xc2\xb7 Triangle: who is in")); // back where it was; the error passed
     // A join that never answers ends after 30 s: the row shows the core's view again.
     padx(kDown);padx(kCross);assert(!std::strcmp(sent,"join 111 224")&&vpend[0]);
     for(int i=0;i<6;i++)step(60*5+1); // the core beats meanwhile (a 30 s gap would be a dead core)
     assert(!vpend[0]&&!shows("Joining\xe2\x80\xa6"));
     // ovl35, the tree: Triangle (or Right) shows who is in a channel under its row, Left or Triangle
     // hides them; the cursor stays on the same row and the window does not jump.
     {const std::string people="U\t222\t900\t-\tMira\nU\t222\t901\tmC\tTheo\nU\t224\t5\t-\tSam\nU\t226\t1\t-\tA\nU\t226\t2\td\tB\nU\t226\t3\t-L\tC\n";
      const std::string tree=moved+people;
      lists_feed(tree);
      assert(vlists.nm==6&&nvrows==5&&vsel[0]==2&&vtop[0]==0&&!std::strcmp(vsel_id[0],"224"));
      padx(kUp);padx(kUp);assert(vsel[0]==0&&vtop[0]==0);
      padx(kTriangle);
      assert(nvrows==7&&vsel[0]==0&&vtop[0]==0&&channel_open("222")&&shows("2 people below")&&shows("Mira")&&shows("in General"));
      assert(!std::strcmp(w(mrow[1].name)->text,"Mira")&&!std::strcmp(w(mrow[2].name)->text,"Theo")&&!std::strcmp(w(mrow[2].time)->text,"CAM"));
      assert(!std::strcmp(w(mrow[3].name)->text,"Raid night")&&ends(w(mrow[1].avatar)->path,"avatar_none.png"));
      // A person's row: Cross joins their channel.
      padx(kDown);assert(vsel[0]==1&&!std::strcmp(vsel_member,"900")&&!std::strcmp(vsel_id[0],"222"));
      sent[0]=0;padx(kCross);assert(!std::strcmp(sent,"join 111 222"));vpend[0]=0;
      // Someone joins: the cursor stays on Mira. Mira leaves: it goes to her channel's row.
      lists_feed(tree+"U\t222\t899\t-\tNew\n");
      assert(nvrows==8&&vsel[0]==1&&!std::strcmp(w(mrow[3].name)->text,"New"));
      std::string gone=tree+"U\t222\t899\t-\tNew\n";gone.erase(gone.find("U\t222\t900\t-\tMira\n"),std::string("U\t222\t900\t-\tMira\n").size());
      lists_feed(gone);assert(nvrows==7&&vsel[0]==0&&!vsel_member[0]);
      // Left on the channel hides them; Right shows them again; Left on a person hides them and goes to the channel.
      padx(kLeft);assert(nvrows==5&&vsel[0]==0&&!channel_open("222"));
      padx(kRight);padx(kDown);assert(nvrows==7&&vsel[0]==1);
      padx(kLeft);assert(nvrows==5&&vsel[0]==0);
      // An empty channel: nothing to open, Cross joins it alone.
      padx(kDown);assert(vsel[0]==1&&!std::strcmp(vsel_id[0],"223"));
      padx(kTriangle);padx(kRight);assert(nvrows==5&&!channel_open("223"));
      sent[0]=0;padx(kCross);assert(!std::strcmp(sent,"join 111 223"));vpend[0]=0;
      // Each server keeps its open channels and its cursor: Overflow open, away to Co-op Club and back.
      padx(kDown);padx(kDown);padx(kDown);assert(vsel[0]==4&&vtop[0]==1);
      padx(kTriangle);assert(nvrows==8&&vsel[0]==4&&vtop[0]==1&&channel_open("226"));
      padx(kSquare);assert(vmode==1);vsel[1]=0;padx(kDown);sent[0]=0;padx(kCross);assert(!std::strcmp(sent,"guild 112"));
      lists_feed(std::string("L\t1\t2\t112\t226\tok\nV\t300\t0\t0\t64000\tLobby\t\nG\t111\t\t3\tNight Shift\nG\t112\t\t0\tCo-op Club\n"));
      assert(vmode==0&&nvrows==1&&shows("Lobby"));
      padx(kSquare);padx(kUp);sent[0]=0;padx(kCross);assert(!std::strcmp(sent,"guild 111")&&!std::strcmp(vsel_id[0],"226"));
      lists_feed(gone);
      assert(vmode==0&&nvrows==8&&vsel[0]==4&&channel_open("226")); // back on Overflow, still open
      assert(shows("Overflow")&&shows("3 people below"));
      vsel[1]=0;}
     // Servers: Square, the shown one marked; Cross shows another server's channels.
     padx(kSquare);assert(vmode==1);assert(shows("Servers"));assert(shows("Co-op Club"));assert(shows("Shown"));assert(shows("3 in voice"));assert(shows("No one in voice"));
     assert(!std::strcmp(w(hint_text[0])->text,"Show")&&!std::strcmp(w(hint_text[3])->text,"Channels")&&ends(w(mrow[0].avatar)->path,"hash_icon.png"));
     padx(kDown);sent[0]=0;padx(kCross);
     assert(!std::strcmp(sent,"guild 112")&&vmode==0&&vsel[0]==0&&!std::strcmp(gpend,"112"));
     assert(!std::strcmp(w(empty_text)->text,"Loading\xe2\x80\xa6")&&w(empty_text)->visible&&shows("Co-op Club"));
     lists_feed(std::string("L\t1\t2\t112\t226\tok\nV\t300\t0\t0\t64000\tLobby\t\nG\t111\t\t3\tNight Shift\nG\t112\t\t0\tCo-op Club\n"));
     assert(!gpend[0]&&shows("Co-op Club")&&shows("Lobby")&&!shows("General")&&!w(empty_text)->visible);
     sent[0]=0;padx(kCross);assert(!std::strcmp(sent,"join 112 300"));
     // A server that never comes: after a few seconds, what the core shows.
     padx(kSquare);assert(vsel[1]==1);padx(kUp);padx(kCross);assert(!std::strcmp(sent,"guild 111")&&gpend[0]); // the selection was kept
     step(60*4+1);assert(!gpend[0]&&shows("Lobby"));
     // ovl35, Friend Activity (its own tab now): avatar, where; Cross joins their channel, a DM call with
     // guild 0; a friend in a channel this account cannot see reads "In a voice channel" and is not joinable.
     const std::string act=kLists+"F\t902\t111\t\t\tSam\tNight Shift \xc2\xb7 In a voice channel\th\tNight Shift\t\n"
         "P\t900\to\tv\t0\t900_ab\tMira\tPlaying Hades\tbrb\nP\t901\ti\trc\t777\t\tTheo\t\t\n";
     lists_feed(act);vpend[0]=0;
     assert(vlists.nf==3&&vlists.f[2].kind=='h'&&!vlists.f[2].channel[0]&&vlists.np==2);
     padx(0x800);assert(page==kActivityPage&&shows("Friend Activity")&&shows("3 friends in voice \xc2\xb7 Triangle: profile"));
     // ovl37: the server and the channel on two lines of their own (an older F record: split at " · ").
     assert(shows("Mira")&&shows("Direct call")&&shows("Night Shift")&&shows("Private voice channel")&&shows("Private")&&shows("DM call"));
     assert(ends(w(mrow[0].avatar)->path,"/av/900_ab.png")&&ends(w(mrow[1].avatar)->path,"avatar_none.png")&&shows("General"));
     assert(!std::strcmp(w(mrow[0].text)->text,"Night Shift")&&!std::strcmp(w(mrow[0].loc)->text,"General")&&w(mrow[0].loc)->visible);
     assert(w(mrow[0].loc)->r.y==kChatY+86&&w(mrow[0].text)->r.y==kChatY+50&&w(mrow[0].text)->size==21);
     assert(!std::strcmp(w(mrow[0].time)->text,"In call")&&ends(w(mrow[0].bg)->path,"msg_row_me.png")&&w(men_focus)->visible);
     assert(!std::strcmp(w(hint_text[3])->text,"Profile")&&w(hint_icon[3])->visible&&ends(w(hint_icon[3])->path,"glyph_triangle.png"));
     sent[0]=0;padx(kCross);assert(!sent[0]&&!w(hint_icon[0])->visible); // Mira is in our call
     padx(kDown);assert(w(hint_icon[0])->visible&&!std::strcmp(w(hint_text[0])->text,"Join"));
     padx(kCross);assert(!std::strcmp(sent,"join 0 777")&&!std::strcmp(vpend,"777"));
     padx(kDown);assert(!w(hint_icon[0])->visible);sent[0]=0;padx(kCross);assert(!sent[0]); // hidden: never joined
     // Triangle: the profile card; Circle goes back to the list, on the same friend.
     padx(kUp);padx(kUp);padx(kTriangle);
     assert(!std::strcmp(prof,"900")&&shows("Mira")&&shows("Online \xc2\xb7 Circle: back")&&shows("brb")&&shows("Playing Hades"));
     assert(shows("Server")&&shows("Night Shift")&&shows("Channel")&&shows("General")&&!w(men_focus)->visible&&!std::strcmp(w(hint_text[1])->text,"Back"));
     assert(!std::strcmp(w(hint_text[0])->text,"Chat")&&!std::strcmp(w(hint_text[3])->text,"Call")&&ends(w(hint_icon[3])->path,"glyph_square.png"));
     sent[0]=0;padx(kTriangle);assert(!sent[0]); // Mira is in our call: nothing to join
     padx(kCircle);assert(open&&!prof[0]&&asel==0&&shows("Friend Activity"));
     // Theo's card: idle, no custom status, a DM call; Triangle joins it from the card, Square calls him.
     padx(kDown);padx(kTriangle);assert(shows("Idle \xc2\xb7 Circle: back")&&shows("No custom status")&&shows("Nothing right now"));
     vpend[0]=0;sent[0]=0;padx(kTriangle);assert(!std::strcmp(sent,"join 0 777"));vpend[0]=0;
     sent[0]=0;padx(kSquare);assert(!std::strcmp(sent,"call 901")&&prof[0]&&page==kActivityPage);vpend[0]=0;
     padx(kCircle);
     // A friend gone from voice: the cursor goes to the row now in their place.
     assert(!std::strcmp(asel_id,"901"));
     const std::string theo="F\t901\t0\t777\t\tTheo\tDirect call\n";
     std::string theo_left=act;theo_left.erase(theo_left.find(theo),theo.size());
     lists_feed(theo_left);assert(vlists.nf==2&&asel==1&&!std::strcmp(asel_id,"902"));
     // Leaving the tab closes a card.
     padx(kTriangle);assert(prof[0]);
     do{step(40);padx(0x400);}while(page!=3);
     assert(!prof[0]&&vmode==0&&!std::strcmp(w(hint_text[3])->text,"Servers"));
     // ovl37, item 3 acceptance: Discord's longest names (100 characters) are readable whole.
     {const std::string server="The Extremely Long Server Name Of The International Retro Gaming Community 2026 Edition xx";
      const std::string chan="General Voice Channel For Late Night Raids And Chill Conversations About Everything Ok yes";
      std::string fancy;for(int k=0;k<40;k++)fancy+="\xf0\x9d\x93\x9c"; // 40 script M, no space: 160 bytes
      assert(server.size()>=85&&chan.size()>=85); // near Discord's 100-character limit
      const std::string longf=act+"F\t903\t111\t224\t\tNova\t"+server.substr(0,60)+"\tg\t"+server+"\t"+chan+"\n"
                             +"F\t904\t111\t226\t\tOla\tx\tg\t"+fancy+"\tLobby\n";
      lists_feed(longf);assert(vlists.nf==5&&!std::strcmp(vlists.f[3].server,server.c_str())&&!std::strcmp(vlists.f[3].chan_name,chan.c_str()));
      assert(!std::strcmp(vlists.f[4].server,fancy.c_str()));
      padx(0x800);assert(page==kActivityPage);for(int k=0;k<6;k++)padx(kUp);
      padx(kDown);padx(kDown);padx(kDown);assert(asel==3);
      // The row: too long for one line each, so "Server · Channel" flows over both lines.
      const int row=asel-atop;
      const std::string flowed=std::string(w(mrow[row].text)->text)+" "+w(mrow[row].loc)->text;
      assert(flowed.rfind(server.substr(0,40),0)==0&&w(mrow[row].text)->size>=14);
      // The card: the whole server and the whole channel, each over two lines that fit.
      padx(kTriangle);assert(!std::strcmp(prof,"903"));
      auto joined=[&](int r){return std::string(w(mrow[r].text)->text)+(w(mrow[r].loc)->text[0]?" ":"")+w(mrow[r].loc)->text;};
      assert(!std::strcmp(w(mrow[2].name)->text,"Server")&&joined(2)==server&&!std::strcmp(w(mrow[3].name)->text,"Channel")&&joined(3)==chan);
      for(int r=2;r<4;r++){const float s=w(mrow[r].text)->size;assert(s>=14&&help_width(w(mrow[r].text)->text,s)<=kLineWide&&help_width(w(mrow[r].loc)->text,s)<=kLineWide);
                           assert(w(mrow[r].text)->r.w==kLineWide&&!w(mrow[r].avatar)->visible&&w(mrow[r].text)->r.x+kLineWide<=kRowX+kRowW);}
      assert(w(mrow[0].avatar)->visible&&w(mrow[0].text)->r.w==kLineW);
      assert(!std::strcmp(w(mrow[3].time)->text,"Triangle joins"));
      padx(kCircle);padx(kDown);padx(kTriangle);assert(!std::strcmp(prof,"904"));
      // 40 four-byte letters, no space: broken between characters, never inside one, nothing lost.
      const std::string both=std::string(w(mrow[2].text)->text)+w(mrow[2].loc)->text;
      assert(both==fancy&&utf8_valid(w(mrow[2].text)->text)&&utf8_valid(w(mrow[2].loc)->text)&&w(mrow[2].loc)->text[0]);
      padx(kCircle);lists_feed(theo_left);padx(0x400);assert(page==3&&!prof[0]);}
     // ovl35, Friends: every friend in the core's order, the offline ones dimmed and saying so; Cross
     // opens the chat (the Chat tab waits for that DM), Square calls, Triangle shows the profile.
     {std::string roster=theo_left+"P\t905\td\t\t0\t\tNia\t\tIn a meeting\nP\t906\tf\t\t0\t\tOto\t\t\nP\t907\tf\t\t0\t\tPia\t\t\n";
      roster.replace(roster.find("\tok\n"),4,"\tok\t9\n"); // nine friends, five sent
      fnote_until=0; // the "Joining the call with Theo..." note of the Activity part above has done its job
      lists_feed(roster);assert(vlists.np==5&&vlists.friends==9);
      do{step(40);padx(0x800);}while(page!=kFriendsPage);
      assert(shows("Friends")&&shows("3 online \xc2\xb7 first 5 of 9")&&!std::strcmp(w(mrow[0].name)->text,"Mira")&&!std::strcmp(w(mrow[0].time)->text,"Online"));
      assert(!std::strcmp(w(mrow[0].text)->text,"brb")&&!std::strcmp(w(mrow[1].time)->text,"Call")&&shows("Call going on \xc2\xb7 Square joins"));
      assert(ends(w(mrow[1].bg)->path,"msg_row_me.png")&&!std::strcmp(w(mrow[2].time)->text,"Busy")&&!std::strcmp(w(mrow[2].text)->text,"In a meeting"));
      assert(!std::strcmp(w(mrow[3].name)->text,"Oto")&&!std::strcmp(w(mrow[3].time)->text,"Offline")&&!std::strcmp(w(mrow[3].text)->text,"Offline"));
      assert(row_dim[3]&&!row_dim[0]&&w(mrow[3].avatar)->tint.r==kDim.r&&w(mrow[0].avatar)->tint.r!=kDim.r);
      assert(!std::strcmp(w(hint_text[0])->text,"Chat")&&!std::strcmp(w(hint_text[3])->text,"Call")&&w(hint_icon[0])->visible&&w(hint_icon[3])->visible);
      // Cross: the chat with Mira (no DM yet): the Chat tab waits with her name.
      sent[0]=0;padx(kCross);assert(!std::strcmp(sent,"dm 900")&&page==1&&!std::strcmp(pend_chan,"new")&&!std::strcmp(pend_title,"Mira"));
      do{step(40);padx(0x800);}while(page!=kFriendsPage);
      assert(fsel==0&&!row_dim[0]&&row_dim[3]);
      // Square on Theo: his DM call is going on, so it is joined.
      padx(kDown);sent[0]=0;padx(kSquare);
      assert(!std::strcmp(sent,"call 901")&&shows("Joining the call with Theo\xe2\x80\xa6")&&!std::strcmp(vpend,"777"));vpend[0]=0;
      // Someone comes online above him: the list re-sorts, the cursor stays on Theo at the same place.
      std::string sorted=roster;
      const std::string oto="P\t906\tf\t\t0\t\tOto\t\t\n";
      sorted.erase(sorted.find(oto),oto.size());
      sorted.insert(sorted.find("P\t900"),"P\t906\to\t\t0\t\tOto\tPlaying Chess\t\n");
      lists_feed(sorted);
      assert(fsel==2&&ftop==1&&!std::strcmp(fsel_id,"901")&&w(men_focus)->r.y==kChatY+kChatStep*1&&!std::strcmp(w(mrow[1].name)->text,"Theo"));
      assert(!std::strcmp(w(mrow[0].name)->text,"Mira")&&row_dim[3]&&!std::strcmp(w(mrow[3].name)->text,"Pia")&&online_friends()==4); // Pia: the only one offline now (the header still says "Joining the call...")
      // Triangle: his card; Cross opens the chat with him (his DM is known: 777); Circle back first.
      padx(kTriangle);assert(!std::strcmp(prof,"901")&&shows("Idle \xc2\xb7 Circle: back"));
      padx(kCircle);assert(!prof[0]&&page==kFriendsPage);
      padx(kTriangle);sent[0]=0;padx(kCross);assert(!std::strcmp(sent,"dm 901")&&page==1&&!std::strcmp(pend_chan,"777")&&!prof[0]);
      do{step(40);padx(0x400);}while(page!=3);}
     // No friends, no channels: the empty states.
     lists_feed("L\t1\t3\t111\t\tok\n");
     assert(w(empty_text)->visible&&!std::strcmp(w(empty_text)->text,"No voice channels")&&!w(men_focus)->visible&&!w(hint_icon[0])->visible);
     std::snprintf(vpend,sizeof vpend,"777");render(b);
     assert(shows("Joining\xe2\x80\xa6")); // a friend's call asked for that has not answered yet
     vpend[0]=0;
     padx(0x800);assert(page==kActivityPage&&!std::strcmp(w(empty_text)->text,"No friends in voice")&&shows("0 friends in voice \xc2\xb7 Triangle: profile"));
     assert(!w(men_focus)->visible&&!w(hint_icon[3])->visible);
     padx(kTriangle);assert(!prof[0]); // nobody to show
     do{step(40);padx(0x400);}while(page!=3);
     // cmd.bin holds 47 characters: a join that would not fit is not sent.
     lists_feed("L\t1\t4\t12345678901234567890123\t\tok\nV\t12345678901234567890123\t0\t0\t0\tLong\t\n");
     sent[0]=0;padx(kCross);assert(!sent[0]&&!vpend[0]);
     // Not a lists feed, or a damaged one: nothing changes, nothing breaks.
     lists_feed(kLists);
     on_lists(nullptr,b);on_lists("",b);on_lists("H\tc\t5\n",b);on_lists("L\t2\t9\t1\t\tok\n",b);on_lists("L",b);
     assert(vlists.nv==5&&vlists.rev==1);
     on_lists("L\t1\t9\t111\t\tok\nV\nV\t\nG\t\t\t\t\nF\t1\t0\t\t\t\t\nV\t5\tx\ty\tz\tOdd\t\n",b);
     assert(vlists.nv==1&&vlists.v[0].users==0&&vlists.ng==0&&vlists.nf==0&&shows("Odd"));
     // ovl35, item 5: names in other scripts show as sent; ill-formed bytes never reach a label (a cut
     // character dropped, a stray byte '?'), in the header (the server) and the rows (the channels).
     on_lists("L\t1\t10\t111\t\tok\nV\t5\t0\t0\t0\tCaf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac \xf0\x9f\x8e\xae\t\nV\t6\t0\t0\t0\tBad\xe9 x\xe6\x97\t\n"
              "G\t111\t\t0\t\xce\x95\xce\xbb\xce\xbb\xce\xac\xce\xb4\xce\xb1 \xce\n",b);
     assert(shows("Caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac \xf0\x9f\x8e\xae")&&shows("Bad? x")&&shows("\xce\x95\xce\xbb\xce\xbb\xce\xac\xce\xb4\xce\xb1 "));
     for(int i=0;i<kMsgRows;i++)assert(utf8_valid(w(mrow[i].name)->text)&&utf8_valid(w(mrow[i].text)->text));
     assert(utf8_valid(w(head_title)->text)&&utf8_valid(w(head_sub)->text));
     on_lists("L\t1\t11\t111\t\tok\nV\t5\tx\ty\tz\tOdd\t\n",b);assert(shows("Odd")); // as the next part expects
     // L1/R1 leave it like any tab: the call page has none of its rows.
     do{step(40);padx(0x800);}while(page!=0);assert(w(tile[0])->visible&&!w(mrow[0].bg)->visible&&!w(men_focus)->visible&&!shows("Odd"));
     sent[0]=0;do{step(40);padx(0x400);}while(page!=3);assert(shows("Odd")&&!sent[0]); // lists came: not asked again
     step(40);padx(0x400);step(40);padx(0x400);assert(page==1);} // on Chat, as the next part expects

    // The core quits: everything closes, the keyboard too, wherever it was.
    on_text(kCall,b);
    chat_feed(kHead,kConvo);
    padx(0x20);assert(page==1&&kb&&capturing);
    on_text("3|x|o|0||0||||||",b);
    assert(!kb&&!capturing&&!w(dock)->visible&&!w(kb_field)->visible&&!strip_on()&&!w(head_title)->visible&&!w(mrow[0].bg)->visible&&
           !w(men_focus)->visible&&!w(in_field)->visible&&!w(tab_badge)->visible);
    on_gesture(oui::Gesture::Chord,b);assert(!capturing&&!w(dock)->visible);
    // Not beating for ten seconds: inert too, from the Mentions tab.
    on_text(kCall,b);
    chat_feed(kHead,kMentions);
    on_gesture(oui::Gesture::Chord,b);assert(page==0);do{step(40);padx(0x400);}while(page!=2);assert(w(men_focus)->visible);
    on_tick(frame+1000,b);
    assert(!capturing&&!w(dock)->visible&&!strip_on()&&!w(men_focus)->visible&&!w(mrow[0].bg)->visible);
    on_text(kCall,b);
    on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
    // Not ours: ignored.
    on_text("1|c|o|1||Raid Night|",b);on_text("",b);on_text(nullptr,b);
    assert(!w(card)->visible&&!w(dock)->visible);
    State s;
    assert(parse("3|c|o|1||0|Big|||||a~~A~t,b~~B~t,c~~C~-,d~~D~-,e~~E~-,f~~F~-,g~~G~-,h~~H~-,i~~I~-",s)&&s.count==8);
    // New settings append to the wire format. Older lines keep both TR defaults.
    assert(parse("3|c|o|0|12:34|12|Raid Night|||0.5.5.0.0.3.1.1.1.0.0|0~~|",s));
    assert(s.set[kPillCorner]==1&&s.set[kCardCorner]==1);
    assert(parse("3|c|o|1||||||0.5.5.1.0.3.1.1.1.0.0.2.3|0~~|",s));
    assert(s.set[kPillCorner]==2&&s.set[kCardCorner]==3);
    assert(s.set[kOpenMode]==0&&s.set[kOpenCombo]==0);
    assert(parse("3|c|o|1||||||0.5.5.1.0.12.1.2.1.4.1.2.3.10.1.65535|0~~|",s));
    assert(s.set[5]==12&&s.set[kHeadsetVolume]==10&&s.set[kOpenMode]==1&&s.set[kOpenCombo]==65535);
    char combo_names[256];oui::combo_text(0x4c0,combo_names,sizeof combo_names);
    assert(!std::strcmp(combo_names,"Circle + Cross + L1"));
    oui::combo_text(kTouchpad|0x200,combo_names,sizeof combo_names);
    assert(!std::strcmp(combo_names,"Touchpad + button 0x200"));
    // Recorder uses monotonic milliseconds, not frame count; all bits stay held.
    oui::ButtonRecorder r;
    assert(!r.poll(kCross,1000)&&!r.armed);assert(!r.poll(0,1001)&&r.armed);
    assert(!r.poll(kL1,1100)&&!r.poll(kL1,5000)); // one bit cannot save
    assert(!r.poll(kL1|kR1,5100)&&!r.poll(kL1|kR1,7099));
    assert(r.poll(kL1|kR1,7100)==int(kL1|kR1));
    r=oui::ButtonRecorder{};r.poll(0,0);
    r.poll(kL1|kR1,100);assert(!r.poll(kL1|kR1|kCircle,2000)); // adding resets timer
    assert(!r.poll(kL1|kR1|kCircle,3999));
    assert(r.poll(kL1|kR1|kCircle,4000)==int(kL1|kR1|kCircle)); // Circle in combo saves
    r=oui::ButtonRecorder{};r.poll(0,0);r.poll(kL1|kR1,100);
    r.poll(kL1,1500);assert(!r.poll(kL1|kR1,1600)&&!r.poll(kL1|kR1,3599));
    assert(r.poll(kL1|kR1,3600)==int(kL1|kR1)); // releasing resets timer
    r=oui::ButtonRecorder{};r.poll(0,0);r.poll(kCircle,100);
    assert(!r.poll(kCircle,2099)&&r.poll(kCircle,2100)==-1);
    r=oui::ButtonRecorder{};r.poll(0,0);
    assert(!r.poll(kTouchpad|kCircle,100)&&r.poll(kTouchpad|kCircle,2100)==int(kTouchpad|kCircle)); // Touchpad fits
    r=oui::ButtonRecorder{};r.poll(0,0);
    assert(!r.poll(0x100000u|kCircle,100)&&!r.poll(0x100000u|kCircle,5000)); // beyond 20 bits: never truncated
    auto live_feed=[&](int mode,int glance,int pc,int cc,const char* people,const char* duration="12:34",int viewers=12,char me='o'){
        char line[1024];
        std::snprintf(line,sizeof line,"3|c|%c|%d|%s|%d|Raid Night|||0.5.5.%d.0.3.1.1.1.0.0.%d.%d|0~~|%s",
                      me,glance,duration,viewers,mode,pc,cc,people);
        on_text(line,b);
    };
    // Card Off never suppresses live status, even with talkers.
    live_feed(0,0,1,1,"11~~Mira~t");
    assert(w(live_background)->visible&&!w(card)->visible&&!w(talk_name[0])->visible);
    // Mode 1 + live + nobody talking: pill only. Even mode 2 cannot show an empty card.
    live_feed(1,0,1,1,"11~~Mira~-");assert(w(live_background)->visible&&!w(card)->visible);
    live_feed(2,1,1,1,"");assert(w(live_background)->visible&&!w(card)->visible);
    // Always: the call's people even when nobody talks; ring and bars only on talkers.
    live_feed(2,1,1,1,"11~~Mira~-,12~~Kenji~m");
    assert(w(card)->visible&&shows("Mira")&&shows("Kenji")&&!w(talk_ring[0])->visible&&!w(talk_bars[1])->visible);
    live_feed(2,1,1,1,"12~~Kenji~t,11~~Mira~-");
    assert(w(card)->visible&&w(talk_ring[0])->visible&&w(talk_bars[0])->visible&&!w(talk_ring[1])->visible);
    live_feed(1,1,1,1,"11~~Mira~-");assert(!w(card)->visible); // defensive: stale glance bit
    // All corner pairs: flush pill, independent card insets, shared 14 px gap.
    for(int pc=0;pc<4;pc++)for(int cc=0;cc<4;cc++){
        live_feed(1,1,pc,cc,"11~~Mira~t,12~~Kenji~t");
        assert(w(live_background)->visible&&w(card)->visible&&w(card)->r.h==148);
        assert(w(live_background)->r.y==(pc<2?0:1080-pill::get(pill::Height)));
        if(pc%2)assert(w(live_background)->r.x+w(live_background)->r.w==1920);
        else assert(w(live_background)->r.x==0);
        const auto layout=pill::layout(pc,0,0,live_time_w,live_count_w);
        char suffix[64];std::snprintf(suffix,sizeof suffix,"_%d_%d.png",pc,int(layout.background.w*2));
        assert(ends(w(live_background)->path,suffix));
        const auto shape=pill::shape(layout.background.w,layout.divider_x,pc);
        assert(shape.radius[pc]==6&&shape.radius[pc^3]==shape.h/2); // shared clamp, raw inner=16
        assert(w(live_icon)->r.x==layout.live.x&&w(live_time)->r.y==layout.time.y);
        assert(w(live_eye)->r.x==layout.eye.x&&w(live_count)->r.x==layout.count.x&&w(live_mic)->r.x==layout.mic.x);
        const float inset=pc==cc?pill::get(pill::Height)+14:34;
        assert(w(card)->r.x==(cc%2?1574:31));
        assert(w(card)->r.y==(cc<2?inset:1080-inset-148));
    }
    // Bottom card grows upward; live ending restores the ordinary bottom inset.
    live_feed(1,1,3,3,"11~~Mira~t");const float bottom=w(card)->r.y+w(card)->r.h;
    live_feed(1,1,3,3,"11~~Mira~t,12~~Kenji~t,13~~Ana~t");
    assert(w(card)->r.h==208&&w(card)->r.y+w(card)->r.h==bottom);
    live_feed(1,1,3,3,"11~~Mira~t","",0);
    assert(!w(live_background)->visible&&w(card)->r.y==1080-34-88);
    // Mic state: normal white mic; muted and deafened both use the red slash.
    live_feed(1,1,1,1,"11~~Mira~t");assert(ends(w(live_mic)->path,"/mic.png"));
    live_feed(1,1,1,1,"11~~Mira~t","12:34",12,'m');assert(ends(w(live_mic)->path,"mic_off.png"));
    live_feed(1,1,1,1,"11~~Mira~t","12:34",12,'d');assert(ends(w(live_mic)->path,"mic_off.png"));
    on_tick(frame_now+1,b);on_tick(frame_now+1,b);on_tick(frame_now+1,b);
    const float short_width=live_time_w,short_viewers=live_count_w;
    live_feed(1,1,1,1,"11~~Mira~t","1:02:45",128);
    assert(shows("1:02:45")&&shows("128"));
    assert(w(live_count)->r.x+w(live_count)->r.w<pill::layout(live_time_w,live_count_w).divider.x);
    on_tick(frame_now+1,b);on_tick(frame_now+1,b);on_tick(frame_now+1,b);
    assert(live_time_w==105.5f&&live_count_w==45.5f&&live_time_w>short_width&&live_count_w>short_viewers); // shared lab measurement slack
    assert(w(live_background)->r.x+w(live_background)->r.w==1920);
    live_feed(1,1,1,1,"11~~Mira~t","1:02:46",129);
    assert(live_probe_wait==0&&live_time_w==105.5f); // stable format: no width jitter
    assert(w(live_time)->size==14&&w(live_time)->weight==1&&w(live_time)->align==1&&w(live_time)->valign==2);
    assert(w(live_count)->r.y==2.5f&&w(live_eye)->r.w==21.5f&&w(live_mic)->r.w==21.5f);
    assert(w(live_mic)->tint.r==1&&w(live_mic)->tint.g==1&&w(live_mic)->tint.b==1);
    live_feed(1,1,1,1,"11~~Mira~t","1:02:46",129,'m');
    assert(w(live_mic)->tint.r==237.f/255&&w(live_mic)->tint.g==60.f/255&&w(live_mic)->tint.b==69.f/255);
    char cached[200];std::snprintf(cached,sizeof cached,"%s",live_image_path);
    struct stat before{},after{};assert(stat(cached,&before)==0);
    const float fixed_width=w(live_background)->r.w;
    for(int i=0;i<20;i++){
        char duration[16];std::snprintf(duration,sizeof duration,"1:02:%02d",i);
        live_feed(0,0,1,1,"",duration,100+i);
        on_tick(frame_now+1,b);
        assert(live_probe_wait==0&&w(live_background)->r.w==fixed_width&&!std::strcmp(cached,live_image_path));
        assert(w(live_time)->visible&&w(live_icon)->visible&&!w(card)->visible);
    }
    assert(stat(cached,&after)==0&&before.st_ino==after.st_ino&&before.st_mtime==after.st_mtime);
    // Corner switch then return must reuse the original PNG without rewriting it.
    live_feed(0,0,0,1,"","1:02:45",128);live_feed(0,0,1,1,"","1:02:45",128);
    assert(stat(cached,&after)==0&&before.st_ino==after.st_ino&&before.st_mtime==after.st_mtime);
    live_feed(0,0,1,1,"","12:34",1);
    assert(w(live_count)->visible&&!std::strcmp(w(live_count)->text,"1"));
    // The shared rasterizer also rejects invalid geometry without hiding native content.
    pill::parameters[pill::RenderScale].value=0;
    live_feed(0,0,3,1,"","1:02:45",9999);
    assert(!live_background_ready&&!w(live_background)->visible&&shows("1:02:45")&&shows("9999"));
    assert(w(live_icon)->visible&&w(live_eye)->visible&&w(live_mic)->visible);
    pill::set(pill::RenderScale,2);
    live_feed(0,0,2,1,"","1:02:45",9999);assert(live_background_ready&&w(live_background)->visible);
    on_text("3|x|o|0|1:02:46|129||||||",b);assert(!w(live_background)->visible&&!w(card)->visible);
    // An unwritable cache (a regular file in place of the directory) never breaks build
    // or native pill content. No console path is used by this test.
    touch("blocked");
    std::snprintf(pill_test_dir,sizeof pill_test_dir,"%s/blocked",temp_dir);
    reset();used=0;
    st.state='c';st.me='d';st.set[3]=0;st.viewers=1;std::snprintf(st.live,sizeof st.live,"12:34");
    assert(build(b)); // Includes an attempted raster write while constructing the live scene.
    live_feed(0,0,1,1,"","12:34",1,'d');
    on_tick(frame_now+1,b);on_tick(frame_now+1,b);on_tick(frame_now+1,b);
    assert(!live_background_ready&&!w(live_background)->visible);
    assert(shows("12:34")&&shows("1")&&w(live_icon)->visible&&w(live_eye)->visible&&w(live_mic)->visible);
    assert(ends(w(live_mic)->path,"mic_off.png")&&w(live_mic)->tint.g==60.f/255);
    // Full recording UI: navigation/gestures suppressed, release gate, ordered saves.
    on_text("3|c|o|0||0|Raid Night|||0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.0|0~~|",b);
    if(!open)on_gesture(oui::Gesture::Chord,b);
    on_pad(kOptionsButton,0,0,b);assert(settings);
    on_pad(kR1,0,0,b);on_pad(kR1,0,0,b);assert(tab==2);
    on_pad(kDown,0,0,b);
    fake_held=kCross;on_pad(kCross,0,0,b);assert(recording&&recorder_active);
    assert(shows("Hold 2 or more buttons for 2 seconds."));
    on_gesture(oui::Gesture::Chord,b);on_pad(kOptionsButton|kCircle|kR1,0,0,b);
    assert(open&&settings&&tab==2&&row==1);
    on_tick(frame_now+1,b);assert(!recorder.armed);
    fake_held=0;on_tick(frame_now+1,b);assert(recorder.armed);
    fake_held=kCircle|kL1;fake_now=200000;on_tick(frame_now+1,b);
    fake_now=201999;on_tick(frame_now+1,b);assert(recording);
    fake_now=202000;on_tick(frame_now+1,b);
    assert(!recording&&record_release&&combo_save==1&&recorder_active);
    assert(!std::strcmp(sent,"set overlay_combo 1088"));
    const auto before_save=std::string(sent);
    on_tick(frame_now+1,b);assert(before_save==sent); // no second write before mask echo
    on_text("3|c|o|0||0|Raid Night|||0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.1088|0~~|",b);
    assert(combo_save==2);on_tick(frame_now+1,b);assert(!std::strcmp(sent,"set overlay_open 1"));
    on_text("3|c|o|0||0|Raid Night|||0.5.5.1.0.3.1.1.1.0.0.1.1.10.1.1088|0~~|",b);
    assert(!combo_save&&configured_mask==1088&&shows("Custom buttons saved"));
    fake_held=0;on_tick(frame_now+1,b);assert(!record_release&&!recorder_active);
    // Circle alone cancels without changing either preference or writing a command.
    fake_held=kCross;on_pad(kCross,0,0,b);fake_held=0;on_tick(frame_now+1,b);
    fake_held=kCircle;fake_now=210000;on_tick(frame_now+1,b);
    const auto before_cancel=std::string(sent);
    fake_now=212000;on_tick(frame_now+1,b);
    assert(!recording&&!combo_save&&before_cancel==sent&&shows("Recording cancelled"));
    fake_held=0;on_tick(frame_now+1,b);
    // Idle closure cancels an armed recording before it can finish or save.
    fake_held=kCross;on_pad(kCross,0,0,b);assert(recording);
    fake_held=0;on_tick(frame_now+1,b);assert(recorder.armed);
    fake_held=kCross|0x4000;fake_now=220000;on_tick(frame_now+1,b);
    assert(recorder.timing&&recorder.combo==fake_held);
    const auto before_idle=std::string(sent);
    on_gesture(oui::Gesture::Chord,b);assert(open&&recording); // user gesture ignored
    fake_now=250001;capturing=false; // watchdog has already returned game focus
    on_gesture(oui::Gesture::ForcedClose,b);
    assert(!open&&!capturing&&!recording&&!record_release&&!recorder_active);
    assert(!recorder.armed&&!recorder.timing&&!recorder.combo&&!recorder.since);
    assert(!combo_save&&!recorded_combo&&!combo_next&&!combo_deadline);
    on_tick(frame_now+1,b);assert(before_idle==sent);
    on_gesture(oui::Gesture::ForcedClose,b);assert(!open&&!capturing); // never reopens
    // The post-recording release gate also blocks user gestures, but not idle close.
    open=true;capturing=true;record_release=true;recorder_active=true;
    combo_save=1;recorded_combo=int(kCross|0x4000);combo_next=frame_now+60;
    on_gesture(oui::Gesture::Chord,b);assert(open&&record_release);
    on_gesture(oui::Gesture::ForcedClose,b);
    assert(!open&&!capturing&&!record_release&&!recorder_active&&!combo_save);
    on_tick(frame_now+1,b);assert(before_idle==sent);
    fake_held=0;on_gesture(oui::Gesture::Chord,b);assert(open&&capturing);
    on_pad(kOptionsButton,0,0,b);assert(settings);
    tab=2;row=1;
    // Core disappearance always releases game capture, even during recording.
    fake_held=kCross;on_pad(kCross,0,0,b);assert(recording);
    on_text("3|x|o|0||0|||||0~~|",b);assert(!recording&&!recorder_active&&!capturing);

    // ---- call media status (docs/OVERLAY-VIDEO-STATUS.md) ----------------------------------------
    // Unit: the people flags. flags[0] as before; L Go Live, C camera, any order, unknown skipped.
    {
        MediaFlags f=decode_person_flags("t");assert(f.base=='t'&&!f.live&&!f.cam);
        f=decode_person_flags("mLC");assert(f.base=='m'&&f.live&&f.cam);
        f=decode_person_flags("-C");assert(f.base=='-'&&!f.live&&f.cam);
        f=decode_person_flags("dXL");assert(f.base=='d'&&f.live&&!f.cam);
        f=decode_person_flags("");assert(f.base=='-'&&!f.live&&!f.cam);
        f=decode_person_flags(nullptr);assert(f.base=='-');
        const char bases[]={'t','m','d','-'};
        for(char base:bases)for(int l=0;l<2;l++)for(int c=0;c<2;c++){
            char out[4];const int n=encode_person_flags(base,l,c,out,sizeof out);
            assert(n==1+l+c&&int(std::strlen(out))==n);
            const MediaFlags g=decode_person_flags(out);
            assert(g.base==base&&g.live==bool(l)&&g.cam==bool(c));}
        char small[3];assert(encode_person_flags('t',true,true,small,sizeof small)==0);
        char out[4];encode_person_flags('x',false,false,out,sizeof out);assert(!std::strcmp(out,"-"));
        // Wire cost: at most two bytes a person; eight people (the core's cap) at most 16 bytes.
        char none[4],both[4];encode_person_flags('t',false,false,none,4);encode_person_flags('t',true,true,both,4);
        assert(std::strlen(both)-std::strlen(none)==2);
        // The core line: an old one-character flag means no media; the new markers parse.
        State s;
        assert(parse("3|c|o|1||0|Call||720p||1~~|11~~Mira~t,12~~Kenji~-",s)&&s.count==2);
        assert(s.people[0].flag=='t'&&!s.people[0].live&&!s.people[0].cam&&!s.people[1].live);
        assert(parse("3|c|o|1||0|Call||720p||1~~|11~~Mira~tL,12~~Kenji~-C,13~~Ana~mLC,14~~Theo~",s)&&s.count==4);
        assert(s.people[0].flag=='t'&&s.people[0].live&&!s.people[0].cam);
        assert(s.people[1].flag=='-'&&!s.people[1].live&&s.people[1].cam);
        assert(s.people[2].flag=='m'&&s.people[2].live&&s.people[2].cam);
        assert(s.people[3].flag=='-'&&!s.people[3].live&&!s.people[3].cam);
        assert(!std::strcmp(media_badge(s.people[0]),"LIVE")&&!std::strcmp(media_badge(s.people[1]),"CAM")&&
               !std::strcmp(media_badge(s.people[2]),"LIVE \xc2\xb7 CAM")&&!media_badge(s.people[3])[0]);
        assert(s.set[kOverlayVideo]==0); // the pref's default: off
        assert(parse("3|c|o|1||0|Call||720p|0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.0.0.100.1|1~~|",s)&&s.set[kOverlayVideo]==1);
    }
    // Unit: the frame's path, staleness and the 1 Hz poll (no file access while off).
    {
        char p[160];
        assert(frame_path("11",p,sizeof p)&&!std::strcmp(p,"/user/data/dcord/overlay/video-11.png"));
        assert(!frame_path("",p,sizeof p)&&!frame_path("../x",p,sizeof p)&&!frame_path("12a",p,sizeof p)&&!frame_path(nullptr,p,sizeof p));
        assert(!frame_path("123456789012345678901234",p,sizeof p)); // 24 digits: not an id of ours
        assert(classify_frame(false,0,100)==Frame::missing);
        assert(classify_frame(true,100,100)==Frame::fresh&&classify_frame(true,97,100)==Frame::fresh);
        assert(classify_frame(true,96,100)==Frame::stale);   // older than 3 s
        assert(classify_frame(true,103,100)==Frame::fresh&&classify_frame(true,104,100)==Frame::stale); // clock skew bound
        frame_stat=fake_stat;frame_wall=fake_wall_s;fake_stats=0;fake_frame_exists=false;
        FramePoll fp;
        for(int i=0;i<50;i++)assert(!poll_frame(fp,false,"11",1000+std::uint64_t(i)*1000)); // off: never looks
        assert(fake_stats==0&&fp.state==Frame::off&&fp.stats==0);
        for(int i=0;i<50;i++)poll_frame(fp,true,nullptr,1000);
        assert(fake_stats==0); // nobody focused: never looks
        assert(poll_frame(fp,true,"11",5000)&&fake_stats==1&&fp.state==Frame::missing);
        assert(!std::strcmp(fake_stat_path,"/user/data/dcord/overlay/video-11.png"));
        fake_frame_exists=true;fake_frame_mtime=fake_wall;
        assert(!poll_frame(fp,true,"11",5999)&&fake_stats==1); // throttled: one stat a second
        assert(poll_frame(fp,true,"11",6000)&&fake_stats==2&&fp.state==Frame::fresh&&fp.mtime==fake_wall);
        assert(!poll_frame(fp,true,"11",7000)&&fake_stats==3); // same frame: nothing to redraw
        fake_wall+=1;fake_frame_mtime=fake_wall;
        assert(poll_frame(fp,true,"11",8000)&&fp.mtime==fake_wall); // a newer frame
        fake_wall+=4; // the writer stopped: older than 3 s
        assert(poll_frame(fp,true,"11",9000)&&fp.state==Frame::stale&&fp.mtime==-1);
        assert(poll_frame(fp,true,"12",9100)&&fp.state==Frame::missing&&fake_stats==5); // another person: status until its poll
        assert(poll_frame(fp,false,"12",9200)&&fp.state==Frame::off&&fake_stats==5);    // off again: no look
        frame_stat=real_frame_stat;frame_wall=real_wall_s;
    }
    // The panel: LIVE / CAM badges, the focus reaching those people, "Watch in app" (a hint and a log
    // line, never a command), and the experimental frame only with the pref on and a fresh file.
    {
        reset();used=0;fake_held=0;assert(build(b));
        assert(used==222&&used<=224);
        frame_stat=fake_stat;frame_wall=fake_wall_s;fake_stats=0;fake_frame_exists=false;fake_wall=1'800'000'000;
        std::uint64_t fr_no=10;
        const char* call="3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~tL,12~~Kenji~-C,13~~Ana~m";
        on_tick(fr_no,b);on_text(call,b);
        on_gesture(oui::Gesture::Chord,b);assert(open&&page==0&&focus==0);
        assert(w(row_badge[0])->visible&&!std::strcmp(w(row_badge[0])->text,"LIVE"));
        assert(w(row_badge[1])->visible&&!std::strcmp(w(row_badge[1])->text,"CAM"));
        assert(!w(row_badge[2])->visible&&w(row_icon[2])->visible&&ends(w(row_icon[2])->path,"mic_off.png")); // the mute mark as before
        assert(shows("Select")&&!shows("Watch in app")&&!w(row_focus)->visible&&w(tile_focus)->visible);
        for(int i=0;i<4;i++)on_pad(kRight,0,0,b);
        assert(focus==0&&!w(row_focus)->visible); // ovl37: Left/Right stay on the tiles
        on_pad(kUp,0,0,b);assert(focus==6&&focused_row()==2&&shows("Select")); // Ana, the bottom row: no media, still focusable
        on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);
        assert(focus==4&&focused_row()==0&&shows("Select")&&w(row_focus)->visible&&!w(tile_focus)->visible);
        sent[0]=0;logs=0;
        on_pad(kCross,0,0,b);assert(psheet&&shows("Watch in app")&&shows("LIVE")); // ovl37: Watch is one of her actions
        on_pad(kDown,0,0,b);on_pad(kDown,0,0,b);on_pad(kDown,0,0,b);assert(prow==2&&w(set_focus)->r.y==kItemY+kItemStep*2);
        on_pad(kCross,0,0,b);
        assert(!sent[0]); // nothing goes to the core: no command, nothing played
        assert(logs==1&&std::strstr(logged,"WATCH in app: user=11 live=1 cam=0 overlay_video=0"));
        assert(shows("Open Discord to watch"));
        fake_now+=kWatchMs;on_tick(++fr_no,b);
        assert(!shows("Open Discord to watch")&&shows("LIVE"));
        on_pad(kCircle,0,0,b);assert(!psheet&&w(row_badge[0])->visible);
        on_pad(kDown,0,0,b);assert(focus==5&&focused_row()==1);
        on_pad(kCross,0,0,b);on_pad(kDown,0,0,b);on_pad(kDown,0,0,b);on_pad(kCross,0,0,b);
        assert(std::strstr(logged,"user=12 live=0 cam=1")&&!sent[0]);
        on_pad(kCircle,0,0,b);assert(!psheet&&focus==5);
        // Pref off (default): focused on a camera for a while, the frame file is never looked at.
        for(int i=0;i<10;i++){fake_now+=1000;on_tick(++fr_no,b);}
        assert(fake_stats==0&&!w(frame_img)->visible);
        on_pad(kDown,0,0,b);assert(focus==6&&shows("Select"));
        on_pad(kDown,0,0,b);assert(focus==0&&shows("Select")); // past the last person: the Mute tile
        on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"mute"));
        on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);assert(focus==5); // and back the other way
        // ovl35: the cursor stays on Kenji whoever talks, and follows him when his row moves.
        for(int k=0;k<6;k++){
            on_text(k%2?"3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-L,12~~Kenji~tC,13~~Ana~t"
                       :"3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~tL,12~~Kenji~-C,13~~Ana~m",b);
            assert(focus==5&&!std::strcmp(focused_media_user(),"12")&&w(row_focus)->r.y==kRowY+kRowStep*1-6);
            assert(!std::strcmp(w(row_name[0])->text,"Mira")&&!std::strcmp(w(row_name[1])->text,"Kenji")&&!std::strcmp(w(row_name[2])->text,"Ana"));}
        on_text("3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|12~~Kenji~tC,13~~Ana~t,11~~Mira~-L",b); // Mira left and came back
        assert(focus==4&&!std::strcmp(focused_media_user(),"12")&&w(row_focus)->r.y==kRowY-6);
        on_text(call,b);assert(focus==5&&!std::strcmp(focused_media_user(),"12"));
        // Pref on: a fresh frame shows left of the panel; stale or missing falls back to the badge.
        const char* call_video="3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.0.0.100.1|1~~|11~~Mira~tL,12~~Kenji~-C,13~~Ana~m";
        on_text(call_video,b);assert(overlay_video_on()&&focus==5);
        fake_now+=1000;on_tick(++fr_no,b);
        assert(fake_stats==1&&!w(frame_img)->visible&&w(row_badge[1])->visible); // missing: status only
        fake_frame_exists=true;fake_frame_mtime=fake_wall;
        fake_now+=500;on_tick(++fr_no,b);assert(fake_stats==1); // throttled
        fake_now+=500;on_tick(++fr_no,b);assert(fake_stats==2);
        assert(w(frame_img)->visible&&!std::strcmp(w(frame_img)->path,"/user/data/dcord/overlay/video-12.png"));
        assert(w(frame_img)->r.w==kFrameW&&w(frame_img)->r.h==kFrameH&&w(frame_img)->r.x+kFrameW<kDockX);
        fake_wall+=4;fake_now+=1000;on_tick(++fr_no,b);
        assert(fake_stats==3&&!w(frame_img)->visible&&w(row_badge[1])->visible); // stale: the badge again
        // Kenji turns his camera off: the focus stays on him (ovl37: everyone is focusable), nothing is polled.
        on_text("3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1.10.0.0.0.100.1|1~~|11~~Mira~tL,12~~Kenji~-,13~~Ana~m",b);
        assert(focus==5&&w(row_focus)->visible&&!w(row_badge[1])->visible&&!focused_media_user());
        const unsigned before=fake_stats;
        for(int i=0;i<5;i++){fake_now+=1000;on_tick(++fr_no,b);}
        assert(fake_stats==before&&!w(frame_img)->visible);
        // An old core (one-character flags): the four tiles only, as before.
        on_text("3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~t,12~~Kenji~-",b);
        for(int i=0;i<4;i++)on_pad(kRight,0,0,b);
        assert(focus==5&&!w(row_badge[0])->visible&&!w(row_badge[1])->visible);
        frame_stat=real_frame_stat;frame_wall=real_wall_s;
        on_gesture(oui::Gesture::ForcedClose,b);
    }
    // ---- ovl37: a call of 20 (K records in lists.bin; the line carries eight) -------------------------
    // Acceptance: with 20 participants every row can be focused and acted on.
    {
        reset();used=0;fake_held=0;assert(build(b));
        assert(used==222&&used<=224); // no new widget
        std::string line="3|c|o|1||0|Big|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|";
        std::string feed="L\t1\t0\t900\t500\tok\t3\n";
        for(int i=0;i<20;i++){
            char one[160];
            std::snprintf(one,sizeof one,"K\t%d\t%s\t%d\t%d\t%s\tPerson %02d\n",100+i,i==7?"mC":i==12?"-L":"-",i==3?150:100,i==5?1:0,i==2?"102_aa":"",i);
            feed+=one;
            if(i<8){std::snprintf(one,sizeof one,"%s%d~~Person %02d~%c",i?",":"",100+i,i,i==1?'t':'-');line+=one;}
        }
        on_text(line.c_str(),b);
        assert(ncrowd==8); // no lists.bin yet: the line's eight
        on_lists(feed.c_str(),b);
        assert(lists_ok&&vlists.nk==20&&ncrowd==20&&crowd[1].p.flag=='t'&&crowd[7].p.flag=='m'&&crowd[7].p.cam&&crowd[12].p.live);
        assert(crowd[3].volume==150&&crowd[5].muted_me&&!std::strcmp(crowd[2].p.avatar,"102_aa"));
        on_gesture(oui::Gesture::Chord,b);assert(open&&page==0&&focus==0);
        assert(shows("Person 00")&&shows("Person 03")&&!shows("Person 04")&&w(row_ring[1])->visible); // talking from the line
        assert(shows("1\xe2\x80\x93""4 of 20 people \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 to see all")&&shows("Volume 150%"));
        on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);on_pad(kUp,0,0,b);assert(focus==kTiles);
        for(int i=0;i<20;i++){ // every person takes the focus, and their row is on screen under it
            assert(focus==kTiles+i&&focused_row()==i&&ptop<=i&&i<ptop+kRows);
            char name[16];std::snprintf(name,sizeof name,"Person %02d",i);
            assert(!std::strcmp(w(row_name[i-ptop])->text,name)&&w(row_name[i-ptop])->visible);
            assert(w(row_focus)->visible&&w(row_focus)->r.y==kRowY+kRowStep*(i-ptop)-6);
            if(i==5)assert(!std::strcmp(w(row_badge[i-ptop])->text,"Muted for you"));
            if(i==7)assert(!std::strcmp(w(row_badge[i-ptop])->text,"CAM"));
            if(i==12){logs=0;sent[0]=0;on_pad(kCross,0,0,b);on_pad(kDown,0,0,b);on_pad(kDown,0,0,b);on_pad(kCross,0,0,b);
                      assert(logs==1&&std::strstr(logged,"user=112 live=1"));on_pad(kCircle,0,0,b);assert(!psheet);}
            on_pad(kDown,0,0,b);
        }
        assert(focus==0&&ptop==16&&shows("17\xe2\x80\x93""20 of 20 people \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 to see all"));
        on_pad(kUp,0,0,b);assert(focus==kTiles+19);
        for(int i=0;i<5;i++)on_pad(kL2,0,0,b);
        assert(focus==kTiles&&ptop==0);
        // ovl37, item 4 acceptance: select a user, mute them and change their volume from the overlay.
        on_pad(kDown,0,0,b);on_pad(kDown,0,0,b);on_pad(kDown,0,0,b);assert(focus==kTiles+3); // Person 03: 150 %
        sent[0]=0;on_pad(kCross,0,0,b);assert(psheet&&!std::strcmp(puser,"103")&&shows("Person 03")&&shows("150%")&&!sent[0]);
        assert(!std::strcmp(w(title)->text,"Person 03")&&w(slider_knob[0])->visible&&w(set_toggle[0])->visible&&ends(w(set_toggle[0])->path,"toggle_off.png"));
        on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"umute 103 1")&&ends(w(set_toggle[0])->path,"toggle_on.png")); // optimistic
        on_pad(kDown,0,0,b);assert(prow==1);
        on_pad(kRight,0,0,b);assert(!std::strcmp(sent,"uvol 103 160")&&shows("160%"));
        on_pad(kLeft,0,0,b);on_pad(kLeft,0,0,b);on_pad(kLeft,0,0,b);assert(!std::strcmp(sent,"uvol 103 130")&&shows("130%"));
        const float knob=w(slider_knob[0])->r.x;on_pad(kLeft,0,0,b);assert(w(slider_knob[0])->r.x<knob);
        for(int k=0;k<30;k++)on_pad(kLeft,0,0,b);
        assert(!std::strcmp(sent,"uvol 103 0")&&shows("0%"));
        sent[0]=0;on_pad(kLeft,0,0,b);assert(!sent[0]); // at 0: nothing more to send
        // A feed from before the core applied it does not step the panel back (pending for 3 s).
        on_lists(feed.c_str(),b);assert(shows("0%")&&crowd[3].volume==0&&crowd[3].muted_me);
        // The core confirms (K: volume 0, muted 1): the row under the sheet says so.
        std::string confirmed=feed;
        {const auto at=confirmed.find("K\t103\t-\t150\t0");assert(at!=std::string::npos);confirmed.replace(at,std::strlen("K\t103\t-\t150\t0"),"K\t103\t-\t0\t1");}
        on_lists(confirmed.c_str(),b);assert(!user_audio_pending("103")&&crowd[3].volume==0&&crowd[3].muted_me);
        on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"uvol 103 100")&&shows("100%")); // Cross on Volume: back to 100 %
        on_pad(kCircle,0,0,b);assert(!psheet&&focus==kTiles+3&&!std::strcmp(w(row_badge[3])->text,"Muted for you"));
        on_lists(feed.c_str(),b);on_pad(kL2,0,0,b);on_pad(kR2,0,0,b);on_pad(kL2,0,0,b);assert(focus==kTiles);
        // A tab switch closes the sheet; the person leaving the call closes it too.
        on_pad(kCross,0,0,b);assert(psheet);on_pad(kR1,0,0,b);assert(!psheet&&page==1);on_pad(kL1,0,0,b);assert(page==0);
        on_pad(kCross,0,0,b);assert(psheet&&!std::strcmp(puser,"100"));
        {std::string left="L\t1\t0\t900\t500\tok\t3\n";
         for(int i=1;i<20;i++){char one[96];std::snprintf(one,sizeof one,"K\t%d\t-\t100\t0\t\tPerson %02d\n",100+i,i);left+=one;}
         on_lists(left.c_str(),b);assert(!psheet&&w(row_bg[0])->visible);
         on_lists(feed.c_str(),b);on_pad(kL2,0,0,b);assert(focus==kTiles);}
        // Someone above the focus leaves: the focus stays on the same person.
        on_pad(kR2,0,0,b);on_pad(kR2,0,0,b);assert(focus==kTiles+8);
        std::string fewer="L\t1\t0\t900\t500\tok\t3\n";
        for(int i=1;i<20;i++){char one[96];std::snprintf(one,sizeof one,"K\t%d\t-\t100\t0\t\tPerson %02d\n",100+i,i);fewer+=one;}
        on_lists(fewer.c_str(),b);assert(ncrowd==19&&focus==kTiles+7&&!std::strcmp(focused_person_user(),"108"));
        // The focused person leaves: the one now in their place.
        std::string gone="L\t1\t0\t900\t500\tok\t3\n";
        for(int i=1;i<20;i++)if(i!=8){char one[96];std::snprintf(one,sizeof one,"K\t%d\t-\t100\t0\t\tPerson %02d\n",100+i,i);gone+=one;}
        on_lists(gone.c_str(),b);assert(ncrowd==18&&focus==kTiles+7&&!std::strcmp(focused_person_user(),"109"));
        // The call ends: no rows, the focus back on the tiles' last spot.
        on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
        assert(ncrowd==0&&focus<kTiles&&!w(row_bg[0])->visible&&!w(row_focus)->visible);
        on_gesture(oui::Gesture::ForcedClose,b);
    }
    // ---- ovl38: a call of 20 seen as the console sees it (report: "the call list shows 8, the call has 15") --
    // The line (text.bin) always carries the first eight people; lists.bin's K records carry everyone. The
    // worker hands lists.bin over after the line, so the panel first has eight, then all of them.
    {
        reset();used=0;fake_held=0;sends.clear();assert(build(b));
        std::uint64_t fr=2000;on_tick(fr,b);
        std::string line="3|c|o|1||0|Twenty|2:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|";
        std::string feed="L\t1\t0\t900\t500\tok\t3\n";
        for(int i=0;i<20;i++){char one[96];
            std::snprintf(one,sizeof one,"K\t%d\t-\t100\t0\t\tCaller %02d\n",200+i,i);feed+=one;
            if(i<8){std::snprintf(one,sizeof one,"%s%d~~Caller %02d~-",i?",":"",200+i,i);line+=one;}}
        on_text(line.c_str(),b);on_gesture(oui::Gesture::Chord,b);
        std::fprintf(stderr,"ovl38 call of 20, line only: %d people listed, header \"%s\"\n",ncrowd,w(head_sub)->visible?w(head_sub)->text:"");
        // ovl38: eight from a full line is not a complete list: "8+", one overlay.log note, one "lists" request.
        assert(ncrowd==8&&crowd_line_only&&shows("1\xe2\x80\x93""4 of 8+ people \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 to see all"));
        assert(sends_of("lists")==1&&std::strstr(logged,"CALL list from the line only: 8 people shown, no K records yet (lists_ok=0 nk=-1)"));
        on_text(line.c_str(),b);line+=",";on_text(line.c_str(),b);line.pop_back();assert(sends_of("lists")==1); // once a call
        on_lists(feed.c_str(),b);
        std::fprintf(stderr,"ovl38 call of 20, after lists.bin: %d people listed, header \"%s\"\n",ncrowd,w(head_sub)->text);
        assert(ncrowd==20&&shows("1\xe2\x80\x93""4 of 20 people \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 to see all"));
        // Every one is reachable by the cursor, one Down at a time, with their row on screen under it.
        for(int k=0;k<12&&focus!=kTiles;k++)on_pad(kUp,0,0,b);
        int reached=0;
        for(int i=0;i<20;i++){
            char name[16];std::snprintf(name,sizeof name,"Caller %02d",i);
            assert(focus==kTiles+i&&focused_row()==i&&ptop<=i&&i<ptop+kRows);
            assert(!std::strcmp(w(row_name[i-ptop])->text,name)&&w(row_name[i-ptop])->visible&&w(row_focus)->r.y==kRowY+kRowStep*(i-ptop)-6);
            ++reached;
            on_text(line.c_str(),b); // the line keeps coming (eight people): the list and the cursor stay
            assert(ncrowd==20&&focus==kTiles+i);
            on_pad(kDown,0,0,b);}
        assert(focus==0); // past the last person: the tiles
        on_pad(kUp,0,0,b);assert(focus==kTiles+19&&!std::strcmp(focused_person_user(),"219")); // and back up to the 20th
        std::fprintf(stderr,"ovl38 call of 20: %d of 20 reached by the cursor\n",reached);
        on_gesture(oui::Gesture::ForcedClose,b);
    }
    // ---- ovl38: who is speaking, shown in place (the rows never move; scroll and cursor untouched) ----
    // The line as the core now writes it (selftest test_overlay_line: empty audio field, then talk).
    {
        reset();used=0;fake_held=0;sends.clear();assert(build(b));
        assert(used==222); // no new widget: ring, wash, coral icon and its height are the row's own
        std::uint64_t fr=3000;on_tick(fr,b);
        std::string people;
        for(int i=0;i<8;i++){char one[48];std::snprintf(one,sizeof one,"%s%d~~Caller %02d~-",i?",":"",300+i,i);people+=one;}
        int secs=0;
        auto line=[&](const char* talk){std::string t="3|c|o|1||0|Talk|2:";char s2[8];std::snprintf(s2,sizeof s2,"%02d",secs++%60);
            t+=s2;t+="|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|"+people+"||"+talk;return t;};
        auto feed_at=[&](const char* talk){fr+=12;on_tick(fr,b);on_text(line(talk).c_str(),b);}; // a line every 200 ms
        std::string feed="L\t1\t0\t900\t500\tok\t3\n";
        for(int i=0;i<20;i++){char one[96];std::snprintf(one,sizeof one,"K\t%d\t%s\t100\t0\t\tCaller %02d\n",300+i,i==9?"m":"-",i);feed+=one;}
        on_text(line("").c_str(),b);on_lists(feed.c_str(),b);on_gesture(oui::Gesture::Chord,b);
        assert(st.talk_wire&&st.ntalk==0&&ncrowd==20);
        for(int k=0;k<12&&focus!=kTiles;k++)on_pad(kUp,0,0,b);
        for(int k=0;k<13;k++)on_pad(kDown,0,0,b);
        const int focus0=focus,ptop0=ptop,r=13-ptop;assert(focus0==kTiles+13&&r>=0&&r<kRows);
        auto same=[](const oui::Color& a,const oui::Color& c){return a.r==c.r&&a.g==c.g&&a.b==c.b&&a.a==c.a;};
        auto order_kept=[&](){
            if(focus!=focus0||ptop!=ptop0||ncrowd!=20)return false;
            for(int i=0;i<20;i++){char id[8];std::snprintf(id,sizeof id,"%d",300+i);if(std::strcmp(crowd[i].p.id,id))return false;}
            for(int i=0;i<kRows;i++){char n[16];std::snprintf(n,sizeof n,"Caller %02d",ptop+i);if(std::strcmp(w(row_name[i])->text,n))return false;}
            return w(row_focus)->r.y==kRowY+kRowStep*r-6;};
        const float icon_y=kRowY+kRowStep*r+48;
        assert(!w(row_ring[r])->visible&&same(w(row_bg[r])->tint,oui::Color{})&&same(w(row_icon[r])->tint,kDim)&&w(row_icon[r])->r.h==36);
        // Caller 13 speaks loudly, Caller 02 (scrolled off) quietly: 13's row lights where it is.
        feed_at("313.5,302.2");
        std::fprintf(stderr,"ovl38 speaking: row %d (Caller 13) ring=%d wash=%d bar=%.0f px, focus/ptop kept=%d\n",r,w(row_ring[r])->visible,
                     same(w(row_bg[r])->tint,kTalkWash),w(row_icon[r])->r.h,order_kept());
        assert(w(row_ring[r])->visible&&same(w(row_bg[r])->tint,kTalkWash)&&same(w(row_icon[r])->tint,kCoral));
        assert(w(row_icon[r])->r.h==36&&w(row_icon[r])->r.y==icon_y); // level 5: the full bar
        assert(order_kept()&&talking_now("302"));
        for(int i=0;i<kRows;i++)if(i!=r)assert(!w(row_ring[i])->visible&&same(w(row_bg[i])->tint,oui::Color{}));
        // A gap between words (one feed without them): still marked, the level one step down (30 px).
        feed_at("302.2");
        assert(w(row_ring[r])->visible&&w(row_icon[r])->r.h==30&&w(row_icon[r])->r.y==icon_y+6&&order_kept());
        // Flicker: 3 s of speech with a gap every other feed: the mark never goes off.
        int offs=0;bool was=true;
        for(int k=0;k<15;k++){feed_at(k%2?"313.3":"");const bool on=w(row_ring[r])->visible;offs+=was&&!on;was=on;assert(order_kept());}
        std::fprintf(stderr,"ovl38 speaking with gaps every 200 ms for 3 s: %d off-blinks\n",offs);
        assert(offs==0);
        // Silence: it goes once its 0.75 s hold runs out (on the tick, without a new line), and only then.
        feed_at("");
        for(int k=0;k<20;k++){on_tick(++fr,b);}
        assert(w(row_ring[r])->visible); // 32 frames since last heard
        for(int k=0;k<20;k++){on_tick(++fr,b);}
        assert(!w(row_ring[r])->visible&&same(w(row_bg[r])->tint,oui::Color{})&&same(w(row_icon[r])->tint,kDim)&&w(row_icon[r])->r.h==36);
        assert(order_kept()&&ntmarks==0);
        // Many people speaking in turn, 10 s: no row moves, the cursor and the window stay, nothing is sent.
        const std::size_t sent_before=sends.size();
        for(int k=0;k<50;k++){char t[64];std::snprintf(t,sizeof t,"%d.%d,%d.%d,%d.%d",300+k%20,1+k%5,300+(k*7)%20,5,300+(k*3)%20,2);
            feed_at(t);assert(order_kept());}
        assert(sends.size()==sent_before);
        // Caller 09 is server-muted (m) yet heard (just unmuted): ring and wash, the mic_off icon keeps its size.
        feed_at("309.5");
        for(int k=0;k<12&&ptop>9;k++)on_pad(kUp,0,0,b);
        {const int r9=9-ptop;assert(r9>=0&&r9<kRows&&w(row_ring[r9])->visible&&w(row_icon[r9])->r.h==36&&ends(w(row_icon[r9])->path,"mic_off.png"));}
        // Scrolling while marks change: the cursor walks every row; marks follow the people, not the rows.
        for(int k=0;k<12&&focus!=kTiles;k++){feed_at("300.4");on_pad(kUp,0,0,b);}
        assert(focus==kTiles&&ptop==0&&w(row_ring[0])->visible&&!w(row_ring[1])->visible);
        for(int i=1;i<20;i++){char t[16];std::snprintf(t,sizeof t,"%d.3",300+i);feed_at(t);on_pad(kDown,0,0,b);
            assert(focus==kTiles+i&&focused_row()==i&&w(row_ring[i-ptop])->visible);}
        // An older core (no talk field): the line's t flags still mark the row, with the same hold.
        for(int k=0;k<60;k++)on_tick(++fr,b);
        for(int k=0;k<30&&focus!=kTiles;k++)on_pad(kUp,0,0,b);
        assert(focus==kTiles&&ptop==0);
        std::string old="3|c|o|1||0|Talk|3:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|300~~Caller 00~-,301~~Caller 01~t";
        fr+=12;on_tick(fr,b);on_text(old.c_str(),b);
        assert(!st.talk_wire&&talking_now("301")&&w(row_ring[1])->visible&&!w(row_ring[0])->visible);
        // Leaving the call: no marks.
        on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);assert(ntmarks==0);
        on_gesture(oui::Gesture::ForcedClose,b);
    }
    // ---- ovl38: muting B never un-mutes A (console report: mute A, mute B, A came back unmuted) --------
    // The panel kept one pending slot for the whole call: B's press dropped A's, and the next feed that
    // had not caught up yet (the 200 ms line, rebuilt from the last lists.bin) showed A unmuted again.
    {
        reset();used=0;fake_held=0;sends.clear();assert(build(b));
        std::uint64_t fr=1000;on_tick(fr,b);
        auto people=[](const char* order,const char* muted){ // K records, in the given order of indexes
            std::string f="L\t1\t0\t900\t500\tok\t3\n";
            for(const char* o=order;*o;o++){const int i=*o-'0';char one[96];
                std::snprintf(one,sizeof one,"K\t%d\t-\t100\t%c\t\tPerson %02d\n",100+i,muted[i],i);f+=one;}
            return f;};
        int secs=0; // the line changes every second (the timer): each one is a new feed
        auto line=[&secs](){char t[600];std::snprintf(t,sizeof t,"3|c|o|1||0|Six|1:%02d|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|100~~Person 00~-,101~~Person 01~-,102~~Person 02~-,103~~Person 03~-,104~~Person 04~-,105~~Person 05~-",secs++%60);return std::string(t);};
        const std::string none=people("012345","000000");
        on_text(line().c_str(),b);on_lists(none.c_str(),b);
        on_gesture(oui::Gesture::Chord,b);assert(open&&page==0&&ncrowd==6);
        for(int k=0;k<12&&focus!=kTiles+1;k++)on_pad(kUp,0,0,b);
        assert(focus==kTiles+1&&!std::strcmp(focused_person_user(),"101"));
        auto muted=[](const char* user){const int at=find_person(user);assert(at>=0);return crowd[at].muted_me;};
        // A: mute for me.
        on_pad(kCross,0,0,b);assert(psheet&&!std::strcmp(puser,"101"));
        on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"umute 101 1")&&muted("101"));
        on_pad(kCircle,0,0,b);on_pad(kDown,0,0,b);assert(!std::strcmp(focused_person_user(),"102"));
        // B: mute for me, at once (before any feed came back).
        on_pad(kCross,0,0,b);on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"umute 102 1"));
        on_pad(kCircle,0,0,b);
        assert(sends_of("umute 101 1")==1&&sends_of("umute 102 1")==1); // two commands, one for each person
        assert(muted("101")&&muted("102"));
        // The line comes back first (every 200 ms); lists.bin still has the old K records.
        on_tick(++fr,b);on_text(line().c_str(),b);
        std::fprintf(stderr,"ovl38 mute A then B, after the line: A muted=%d B muted=%d\n",muted("101"),muted("102"));
        assert(muted("101")&&muted("102"));
        // Rows: both read "Muted for you".
        assert(!std::strcmp(w(row_badge[1-ptop])->text,"Muted for you")&&!std::strcmp(w(row_badge[2-ptop])->text,"Muted for you"));
        // The core applied only B (cmd.bin is one slot, read every 200 ms: A's command can be overwritten).
        on_lists(people("012345","001000").c_str(),b);
        std::fprintf(stderr,"ovl38 mute A then B, B confirmed only: A muted=%d B muted=%d\n",muted("101"),muted("102"));
        assert(muted("101")&&muted("102"));
        // The panel asks for A again (same command, a fresh seq) until a K record confirms it.
        for(int k=0;k<40;k++)on_tick(++fr,b);
        assert(sends_of("umute 101 1")>=2&&sends_of("umute 102 1")==1);
        on_lists(people("012345","011000").c_str(),b);assert(muted("101")&&muted("102"));
        const std::size_t asked=sends.size();
        for(int k=0;k<300;k++)on_tick(++fr,b);
        assert(sends.size()==asked); // confirmed: nothing more is sent
        // Volume and mute of different people are separate records too.
        on_pad(kUp,0,0,b);on_pad(kCross,0,0,b);assert(!std::strcmp(puser,"101"));on_pad(kDown,0,0,b);on_pad(kRight,0,0,b);
        assert(!std::strcmp(sent,"uvol 101 110"));on_pad(kCircle,0,0,b);
        on_pad(kDown,0,0,b);on_pad(kCross,0,0,b);assert(!std::strcmp(puser,"102"));
        on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"umute 102 0")&&!muted("102")&&muted("101"));on_pad(kCircle,0,0,b);
        on_text(line().c_str(),b);
        assert(muted("101")&&!muted("102")&&crowd[find_person("101")].volume==110);
        // The list is rebuilt in another order (the core's view of the call changed): values stay with the person.
        on_lists(people("543210","011000").c_str(),b);
        assert(!std::strcmp(crowd[0].p.id,"105")&&muted("101")&&!muted("102")&&crowd[find_person("101")].volume==110);
        on_lists(people("543210","010000").c_str(),b);on_text(line().c_str(),b);
        assert(muted("101")&&!muted("102")&&crowd[find_person("101")].volume==110);
        // A leaves the call: their record goes. Back with the core's values (here: none), nothing old returns.
        on_lists(people("02345","000000").c_str(),b);assert(find_person("101")<0&&!user_audio_known("101"));
        for(int k=0;k<400;k++)on_tick(++fr,b);
        on_lists(people("012345","000000").c_str(),b);assert(!muted("101")&&crowd[find_person("101")].volume==100);
        // Leaving the call drops every record.
        on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);assert(ncrowd==0&&!user_audio_known("102"));
        on_gesture(oui::Gesture::ForcedClose,b);
    }
    // ---- ovl37: a server with 130 voice channels (the cap was 48) ------------------------------------
    {
        reset();used=0;fake_held=0;assert(build(b));
        std::uint64_t fr=500;on_tick(fr,b);
        on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);
        std::string feed="L\t1\t0\t900\t\tok\t0\t130\nG\t900\t\t0\tBig Server\n";
        for(int i=0;i<130;i++){char one[96];std::snprintf(one,sizeof one,"V\t%d\t0\t0\t64000\tRoom %03d\t\n",7000+i,i);feed+=one;}
        on_lists(feed.c_str(),b);assert(vlists.nv==130&&vlists.voice_total==130&&nvrows==130);
        on_gesture(oui::Gesture::Chord,b);set_page(3,b);for(int i=0;i<10;i++)on_tick(++fr,b);
        assert(page==3&&shows("Big Server")&&shows("1 of 130 \xc2\xb7 Triangle: who is in")&&shows("Room 000"));
        for(int i=1;i<130;i++){on_pad(kDown,0,0,b);assert(vsel[0]==i&&vtop[0]<=i&&i<vtop[0]+kMsgRows);}
        assert(shows("130 of 130 \xc2\xb7 Triangle: who is in")&&shows("Room 129")&&!std::strcmp(w(mrow[3].name)->text,"Room 129"));
        sent[0]=0;on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"join 900 7129")); // the last one joins
        for(int i=0;i<40;i++)on_pad(kL2,0,0,b); // L2: four at a time, back to the first
        assert(vsel[0]==0&&vtop[0]==0&&shows("Room 000"));
        on_pad(kR2,0,0,b);assert(vsel[0]==4);
        // More than the feed carries (a 230-channel server: 200 sent): the header says so.
        std::string big="L\t1\t0\t901\t\tok\t0\t230\nG\t901\t\t0\tHuge\n";
        for(int i=0;i<210;i++){char one[96];std::snprintf(one,sizeof one,"V\t%d\t0\t0\t64000\tHall %03d\t\n",8000+i,i);big+=one;}
        on_lists(big.c_str(),b);assert(vlists.nv==OVL_MAX_CHANNELS&&vlists.voice_total==230);
        assert(shows("Joining\xe2\x80\xa6")); // the join above is still waiting for its outcome
        for(int k=0;k<31;k++){fr+=60;on_tick(fr,b);on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b);} // it never came (the core beats meanwhile)
        assert(open&&page==3&&!vpend[0]); // the header goes back to the list
        assert(shows("1 of 200 \xc2\xb7 first 200 of 230 listed"));
        on_gesture(oui::Gesture::ForcedClose,b);
    }
    // ---- ovl37: after leaving a call the Voice tab keeps that server (the core keeps sending it) --------
    {
        reset();used=0;fake_held=0;assert(build(b));
        std::uint64_t fr=900;on_tick(fr,b);
        const char* tree="G\t900\t\t2\tRaid Hall\nV\t71\t0\t0\t64000\tLobby\t\nV\t72\t2\t0\t64000\tRaid\tMira, Theo\nV\t73\t0\t0\t64000\tAFK\t\n";
        on_text("3|c|o|1||0|Raid|1:00|720p|0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|11~~Mira~-",b);
        on_lists((std::string("L\t1\t0\t900\t72\tok\t0\t3\n")+tree).c_str(),b);
        on_gesture(oui::Gesture::Chord,b);set_page(3,b);for(int i=0;i<10;i++)on_tick(++fr,b);
        on_pad(kDown,0,0,b);assert(vsel[0]==1&&shows("In call")&&shows("Raid Hall"));
        on_text("3|-|o|1||0||||0.5.5.1.0.3.1.1.1.0.0.1.1|1~~|",b); // left the call
        on_lists((std::string("L\t1\t0\t900\t\tok\t0\t3\n")+tree).c_str(),b); // the core: same server, no current
        assert(page==3&&shows("Raid Hall")&&shows("Raid")&&!shows("In call")&&vsel[0]==1);
        sent[0]=0;on_pad(kCross,0,0,b);assert(!std::strcmp(sent,"join 900 72")); // rejoin: one press
        on_gesture(oui::Gesture::ForcedClose,b);
    }
    // Bounded removal of this test's own flat temporary cache .
    DIR* dir=opendir(temp_dir);assert(dir);
    for(unsigned i=0;i<256;i++){
        const auto* entry=readdir(dir);if(!entry)break;
        if(entry->d_name[0]=='.')continue;
        char path[256];const int n=std::snprintf(path,sizeof path,"%s/%s",temp_dir,entry->d_name);
        assert(n>0&&std::size_t(n)<sizeof path);assert(unlink(path)==0);
    }
    closedir(dir);assert(rmdir(temp_dir)==0);
    std::puts("discord app: ok");
    return 0;
}
