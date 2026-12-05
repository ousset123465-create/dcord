// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol.hpp"
#include "log_rotation.hpp"
#include "overlay_log.hpp"
#include "hook.hpp"
#include "hook_diagnostics.hpp"
#include "focus_route.hpp"
#include "pad_handled.hpp"
#include "../app/overlay_ui.hpp"
#include "../app/overlay_buttons.hpp"
#include "../app/overlay_app.cpp"
#include "../../../src/utf8_safe.h" // ovl35: every label's text well-formed before mono_string_new
#include "../../../src/overlay_lists.h" // ovl37: OVL_LISTS_MAX, lists.bin's size on both sides
#include "../../../src/glyph_cover.h"   // ovl37: what the PS5 system fonts draw, and the fallback for the rest
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <cerrno>
#include "../../../src/voice_relay.h"
#include "relay_audio.hpp"
using namespace overlay;
#ifndef OVERLAY_BUILD
#define OVERLAY_BUILD 0ULL
#endif
namespace {
using Object=void;using Method=void;using Update=void(*)(Object*);
using PadCall=PadData(*)(int);
using ShareCall=void(*)(void*);
constexpr int kind_void=1,kind_class=0x12,kind_valuetype=0x11;
constexpr std::uint32_t bit_l3=0x4000,bit_r3=0x8000;
// Hold Options: the game takes the press first (most open their pause menu), then the
// panel opens over it: the pause for games that do not pause for the system menu.
constexpr std::uint32_t bit_options=0x100;
std::atomic<std::uint64_t> options_hold_ms{600}; // the app's setting (Builder::set_hold)
constexpr unsigned create_attempt_limit=3,create_delay_ticks=30,text_period_ticks=12;
Request request;
Hook update_hook_store,pad_hook_store,share_hook_store;
void* domain=nullptr;
void* resolved_update_entry=nullptr;
Method* find_scene=nullptr;
Method* root_getter=nullptr;
void* class_widget=nullptr,*class_panel=nullptr,*class_label=nullptr,*class_font=nullptr;
void* class_application=nullptr,*class_scene=nullptr;
Method* method_append=nullptr,*method_find=nullptr,*method_font_ctor=nullptr;
// Pictures (optional: without them the overlay has panels and text only).
void* class_image=nullptr,*class_asset=nullptr;Method* method_asset_ctor=nullptr;
Method* method_text_width=nullptr; // Label.GetTextWidth(): where the keyboard's caret goes
std::atomic<Update> original{nullptr};
std::atomic<PadCall> pad_original{nullptr};
std::atomic<ShareCall> share_original{nullptr};
std::atomic<bool> enabled{false},input_enabled{false},teardown{false};
std::atomic<std::uint64_t> updates{0},pad_polls{0};
std::atomic<unsigned> scene_attempts{0},create_attempts{0},text_updates{0},share_events{0},chords{0},double_presses{0};
std::atomic<std::uint32_t> last_buttons{0};
std::atomic<std::uint64_t> last_share_at{0};
std::atomic<int> game_found{0},root_found{0},widgets_created{0},widget_removed{0};
std::atomic<bool> gesture_requested{false},options_fired{false},recording_buttons{false},gesture_release{false};
std::atomic<std::uint32_t> opening_buttons{bit_options};
std::atomic<std::uint64_t> options_since{0};
// The mute chord, while the panel is closed: all of mute_buttons held together for mute_hold_ms
// toggles the mic (the app sends cmd.bin "mute"), once per hold. It only watches: pad_hook returns
// the pad data unchanged, so the game and ShellUI still get every one of these presses. Set by the
// app from the core's overlay_mute_chord preference (Builder::set_mute_chord); 0 or a single
// button is off, and so is the opening gesture's own mask (it would never open again).
// While the whole mute chord is held, the opening gesture does not count (Options + Square must
// not also open the panel after the hold time); it counts again once the chord is let go.
constexpr std::uint64_t mute_hold_ms=400;
std::atomic<std::uint32_t> mute_buttons{0};
std::atomic<std::uint64_t> mute_since[8]{};
std::atomic<bool> mute_fired[8]{},open_blocked[8]{};
std::atomic<bool> mute_requested{false};
std::atomic<unsigned> mute_chords{0};
// The opening mask, or 0 when the mute chord is off (empty, one button, or the opening mask).
std::uint32_t mute_mask(std::uint32_t open){
    const auto m=mute_buttons.load(std::memory_order_relaxed);
    return m&&(m&(m-1))&&m!=open?m:0;}
// Capture (the app's panel is open): pad_hook ORs newly pressed buttons in and keeps the
// left stick; the UI thread hands them to app::on_pad.
std::atomic<bool> capture{false};
std::atomic<std::uint32_t> pending_down{0},stick_x{0},stick_y{0};
// Custom closing chords reserve member presses until release. A completed hold
// consumes its members until they are physically released, even across closure.
// Use the same device slots as repeats; another pad's idle poll releases nothing.
std::atomic<std::uint32_t> deferred_down[8]{},consumed_buttons[8]{},held_by_pad[8]{};
std::atomic<std::uint64_t> held_at[8]{};
int pad_slot(int device){return device<0?0:device&7;}
void clear_deferred_down(){
    for(auto& down:deferred_down)down.store(0,std::memory_order_release);
}
std::atomic<unsigned> pad_logged{0};
std::uint64_t command_seq=0;                 // UI thread only
// Holding the game while the panel is open (the system menu's way): the impose status set
// and controller focus with the system. game_app is whose focus to give back.
std::atomic<bool> holding{false};
std::atomic<bool> repeat_reset{false}; // capture went on: no button counts as held from before
std::atomic<int> game_app{-1};
// The hold's idle clock: the last press the panel handled (pad_handled.hpp), not any press.
std::atomic<std::uint64_t> last_input_ms{0};
unsigned ignored_presses=0; // UI thread only: frames of presses that did not restart it, this hold
#ifndef OVERLAY_APP_LAB
constexpr std::uint64_t hold_idle_ms=30000;  // no button reaches us this long: give it back
#endif
// Ways out of a hold that do not depend on the app layer (discord_app.inc) behaving. While the panel
// holds, ShellUI's own menus get a quiet pad and may have their input events suspended, so a panel
// that stops answering would otherwise keep the PS5's menus deaf for as long as buttons are pressed
// (each press restarted hold_idle_ms until deliverables-29: now only a press the panel handled does,
// pad_handled.hpp). deliverables-28/BUILD-LOG.md, task B.
constexpr std::uint64_t core_stale_ms=15000;  // text.bin unchanged this long (the core beats every 1 s)
constexpr std::uint64_t escape_hold_ms=4000;  // Circle alone held this long always closes the panel
constexpr std::uint64_t ui_stall_ms=10000;    // worker thread: Update not run this long while holding
constexpr std::uint32_t bit_circle=0x40;
std::atomic<std::uint64_t> text_changed_ms{0}; // refresh_text: when text.bin last changed
std::atomic<std::uint64_t> circle_since[8]{};
std::atomic<bool> escape_fired[8]{};
std::atomic<bool> escape_requested{false};    // pad thread -> UI thread
std::atomic<bool> managed_release_due{false}; // worker watchdog -> UI thread: the Mono half of a release
unsigned resume_retries=0;                    // UI thread only
// UI thread only. Pinned (1) handles like the reference: scene graph objects
// and the captured Application instance survive GC moves.
std::uint32_t app_handle=0,root_scene_handle=0,scene_handle=0,scene_root_handle=0;
bool removal_requested=false,cleanup_retry_used=false;
constexpr std::size_t text_limit=2048;      // text.bin, bytes
constexpr std::size_t chat_limit=16384;     // chat.bin, bytes
constexpr std::size_t lists_limit=OVL_LISTS_MAX; // lists.bin, bytes: the writer's own constant (ovl37; 32768 in ovl35-36)
char last_text[text_limit]{};                // UI thread only
char last_chat[chat_limit]{};                // UI thread only
char last_lists[lists_limit]{};              // UI thread only
float ui_screen_w=1920,ui_screen_h=1080;     // UI thread only
struct WidgetSlot{std::uint32_t handle=0,asset=0;bool label=false;char path[160]{};};
// Bounded pool: Discord UI uses 213 widgets including the button recorder, the status strip and the Voice tab.
// 224 slots cost about 38 KB plus at most 448 pinned handles.
constexpr std::uint32_t widget_limit=224;
WidgetSlot widget_slots[widget_limit];       // UI thread only, app-facing ids
static_assert(std::atomic<Update>::is_always_lock_free&&std::atomic<PadCall>::is_always_lock_free&&
    std::atomic<ShareCall>::is_always_lock_free&&std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(sizeof(PadData)==36&&offsetof(PadData,buttons)==4&&offsetof(PadData,down)==12&&
    offsetof(PadData,lx)==20&&offsetof(PadData,ry)==32);
template<class T>T fn(Function which){return reinterpret_cast<T>(request.functions[which]);}
// overlay.log (overlay_log.hpp): what the user did and what the overlay did about it, one
// timestamped line each, in the file the core also writes when it handles a command.
void olog(const char* format,...){
    static std::atomic_flag busy=ATOMIC_FLAG_INIT; // pad thread, UI thread and worker thread
    char line[512];
    timespec wall{};(void)clock_gettime(CLOCK_REALTIME,&wall);
    int at=overlay_log::stamp(line,sizeof line,wall.tv_sec,wall.tv_nsec/1000000,now_ms(),"worker");
    if(at<0||std::size_t(at)>=sizeof line-2)return;
    va_list ap;va_start(ap,format);int n=std::vsnprintf(line+at,sizeof line-std::size_t(at)-1,format,ap);va_end(ap);
    if(n<0)return;
    std::size_t len=std::strlen(line);line[len]='\n';line[len+1]=0;
    while(busy.test_and_set(std::memory_order_acquire)){}
    FILE* f=std::fopen(overlay_log::worker_path,"a");
    if(f)f=rotate_log(f,overlay_log::worker_path);
    if(f){std::fputs(line,f);std::fclose(f);} // one write: the core appends to the same file
    busy.clear(std::memory_order_release);
}
void note(const char* format,...){
    // The relay thread and the UI/pad hooks log concurrently: one writer at a time, so two
    // writers can't both rotate and replace the backup. Spin lock: the worker imports no pthread.
    static std::atomic_flag busy=ATOMIC_FLAG_INIT;
    while(busy.test_and_set(std::memory_order_acquire)){}
    char p[256];FILE* f=path(p,sizeof p,worker_logs,"overlay-worker.log")?std::fopen(p,"a"):nullptr;
    if(f)f=rotate_log(f,p);
    if(f){
        std::fprintf(f,"[overlay-worker pid=%d token=%llu ms=%llu] ",getpid(),(unsigned long long)request.token,(unsigned long long)now_ms());
        va_list ap;va_start(ap,format);std::vfprintf(f,format,ap);va_end(ap);std::fputc('\n',f);std::fclose(f);
    }
    busy.clear(std::memory_order_release);
}
void* invoke(Method* method,void* instance,void** args,bool& ok){
    void* exception=nullptr;void* result=fn<void*(*)(void*,void*,void**,void**)>(RuntimeInvoke)(method,instance,args,&exception);
    ok=exception==nullptr;return result;
}
bool signature(Method* m,bool instance,unsigned count,int return_kind){
    void* sig=fn<void*(*)(void*)>(MethodSignature)(m);if(!sig)return false;
    if(bool(fn<int(*)(void*)>(SignatureInstance)(sig))!=instance||fn<unsigned(*)(void*)>(SignatureCount)(sig)!=count)return false;
    void* type=fn<void*(*)(void*)>(SignatureReturn)(sig);return type&&fn<int(*)(void*)>(TypeKind)(type)==return_kind;
}
void* image(const char* path){
    void* assembly=fn<void*(*)(void*,const char*)>(AssemblyOpen)(domain,path);
    return assembly?fn<void*(*)(void*)>(AssemblyImage)(assembly):nullptr;
}
Method* method(void* img,const char* ns,const char* klass,const char* name,int count){
    if(!img)return nullptr;void* type=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(img,ns,klass);
    return type?fn<void*(*)(void*,const char*,int)>(MethodFromName)(type,name,count):nullptr;
}
// Property access: the compiled accessor is called directly for ABI-simple
// parameters and through mono_runtime_invoke for value-type parameters, which
// boxes from the pointed-to bytes.
// kabuki-style: every accessor through mono_runtime_invoke (13.x-proven);
// managed exceptions are logged with their type name.
void* invoke_ex(Method* method,void* instance,void** args,bool& ok,void** exception){
    void* result=fn<void*(*)(void*,void*,void**,void**)>(RuntimeInvoke)(method,instance,args,exception);
    ok=*exception==nullptr;return result;
}
bool describe_exception(const char* what,void* exception){
    if(!exception)return true;
    void* type=fn<void*(*)(void*)>(ObjectClass)(exception);
    const char* name=type?fn<const char*(*)(void*)>(ClassNameGet)(type):nullptr;
    note("EXC %s type=%s",what,name?name:"?");
    return false;
}
// value: for value-type parameters a pointer to the bytes; for reference
// parameters (string, font) the object pointer itself.
Method* method_inherited(void* klass,const char* name,int count){
    for(void* walk=klass;walk;){
        if(Method* m=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(walk,name,count))return m;
        walk=fn<void*(*)(void*)>(ClassParent)(walk);}
    return nullptr;
}
// The overload of name whose one parameter has this type (ImageAsset has two 1-argument
// constructors: a file's URI and a texture).
Method* method_taking(void* klass,const char* name,const char* param){
    void* iter=nullptr;
    for(int i=0;klass&&i<400;i++){
        Method* m=fn<Method*(*)(void*,void**)>(ClassMethods)(klass,&iter);if(!m)break;
        const char* n=fn<const char*(*)(void*)>(MethodName)(m);
        if(!n||std::strcmp(n,name))continue;
        void* sig=fn<void*(*)(void*)>(MethodSignature)(m);
        if(!sig||fn<unsigned(*)(void*)>(SignatureCount)(sig)!=1)continue;
        void* piter=nullptr;void* type=fn<void*(*)(void*,void**)>(SignatureParams)(sig,&piter);
        const char* t=type?fn<const char*(*)(void*)>(TypeName)(type):nullptr;
        if(t&&!std::strcmp(t,param))return m;}
    return nullptr;
}
bool prop_get_object(void* klass,void* obj,const char* name,void** out){
    if(!klass||!obj||!out)return false;
    void* prop=fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name);
    if(!prop){note("PROP miss get %s",name);return false;}
    Method* getter=fn<Method*(*)(void*)>(PropertyGetter)(prop);
    if(!getter){note("PROP write-only %s",name);return false;}
    void* exception=nullptr;bool ok=false;
    void* result=invoke_ex(getter,obj,nullptr,ok,&exception);
    if(!ok){describe_exception(name,exception);return false;}
        *out=result;return result!=nullptr;
}
bool prop_get_bool(void* klass,void* obj,const char* name,bool* out){
    void* result=nullptr;
    if(!prop_get_object(klass,obj,name,&result))return false;
    void* unboxed=fn<void*(*)(void*)>(ObjectUnbox)(result);
    if(!unboxed)return false;
    *out=*static_cast<unsigned char*>(unboxed)!=0;return true;
}
bool prop_set(void* klass,void* obj,const char* name,void* value){
    if(!klass||!obj)return false;
    void* prop=fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name);
    if(!prop){note("PROP miss %s",name);return false;}
    Method* setter=fn<Method*(*)(void*)>(PropertySetter)(prop);
    if(!setter){note("PROP read-only %s",name);return false;}
    void* args[1];args[0]=value;void* exception=nullptr;bool ok=false;
    invoke_ex(setter,obj,args,ok,&exception);
    if(!ok){describe_exception(name,exception);return false;}
    return true;
}
bool prop_set_float(void* k,void* o,const char* n,float v){return prop_set(k,o,n,&v);}
bool prop_set_int(void* k,void* o,const char* n,int v){return prop_set(k,o,n,&v);}
bool prop_get_float(void* klass,void* obj,const char* name,float& out){
    if(!klass||!obj)return false;
    void* prop=fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name);
    if(!prop){note("PROP miss get %s",name);return false;}
    Method* getter=fn<Method*(*)(void*)>(PropertyGetter)(prop);
    if(!getter){note("PROP write-only %s",name);return false;}
    void* exception=nullptr;bool ok=false;
    void* result=invoke_ex(getter,obj,nullptr,ok,&exception);
    if(!ok||!result){describe_exception(name,exception);return false;}
    void* unboxed=fn<void*(*)(void*)>(ObjectUnbox)(result);
    if(!unboxed)return false;
    out=*static_cast<float*>(unboxed);return true;
}
// Sce.PlayStation.PUI.UIColor on 13.00 (logged by describe_types, 2026-11-03): four floats
// and an HDR flag, 20 bytes. 12.x's float[4] left the flag to whatever followed on the
// stack, and a set flag turned every colour white.
struct UiColor {float r,g,b,a;bool hdr;char pad[3];};
static_assert(sizeof(UiColor)==20);
// The app's colours are sRGB (as on any screen); PUI blends in linear light, so dark ones
// came out light (#22252c showed as a pale grey-blue on 13.00). Alpha stays as it is.
float linear(float v){return v<=0.04045f?v/12.92f:std::pow((v+0.055f)/1.055f,2.4f);}
UiColor ui_color(const oui::Color& c){return UiColor{linear(c.r),linear(c.g),linear(c.b),c.a,false,{}};}
// Our colours, not the system skin's (Widget.FollowSkin*).
void no_skin(void* klass,void* widget){
    int no=0;
    (void)prop_set_int(klass,widget,"FollowSkinBackgroundColor",no);
    (void)prop_set_int(klass,widget,"FollowSkinFontColor",no);
}
void observe_scene(){
    scene_attempts.fetch_add(1,std::memory_order_relaxed);
    auto text=fn<void*(*)(void*,const char*)>(StringNew)(domain,"Game");if(!text)return;
    void* args[]={text};bool ok=false;void* scene=invoke(find_scene,nullptr,args,ok);if(!ok||!scene)return;
    auto handle=fn<std::uint32_t(*)(void*,int)>(GcNew)(scene,0);if(!handle)return;
    scene=fn<void*(*)(std::uint32_t)>(GcTarget)(handle);
    if(scene){game_found.store(1,std::memory_order_release);
        void* root=invoke(root_getter,scene,nullptr,ok);if(ok&&root)root_found.store(1,std::memory_order_release);}
    fn<void(*)(std::uint32_t)>(GcFree)(handle);
}
bool append_child(void* parent,void* child){
    void* args[1];args[0]=child;bool ok=false;invoke(method_append,parent,args,ok);return ok;
}
// A feed file into out (NUL-terminated): false when it is missing, too long for limit, or holds a NUL.
template<std::size_t Limit>bool load_feed(const char* name,char* out,std::size_t n){
    char p[256];if(!path(p,sizeof p,worker_dir,name))return false;
    FILE* f=std::fopen(p,"rb");if(!f)return false;
    static char raw[Limit]; // UI thread only; the chat feed is too big for the stack
    std::size_t got=std::fread(raw,1,sizeof raw,f);
    // A full buffer means the file is too long: never display a silent prefix.
    bool ok=!std::ferror(f)&&got<sizeof raw&&!std::memchr(raw,0,got);
    std::fclose(f);if(!ok||!got)return false;
    while(got&&(raw[got-1]=='\n'||raw[got-1]=='\r'))--got;
    if(got&&(raw[got-1]&0xc0)==0x80){ // may end inside a multi-byte sequence
        std::size_t run=1;
        while(run<got&&run<4&&(raw[got-run]&0xc0)==0x80)++run;
        std::uint8_t lead=raw[got-run];
        std::size_t need=(lead&0xe0)==0xc0?2:(lead&0xf0)==0xe0?3:(lead&0xf8)==0xf0?4:0;
        if(need!=run)got-=(need==0?run-1:run); // orphan continuations vs truncated/malformed sequence
    }
    if(!got||got+1>n)return false;
    std::memcpy(out,raw,got);out[got]=0;return true;
}
// ---- oui::Builder engine implementation (all UI-thread) --------------------
void* slot_object(std::uint32_t index){
    return index&&index<=widget_limit&&widget_slots[index-1].handle?
        fn<void*(*)(std::uint32_t)>(GcTarget)(widget_slots[index-1].handle):nullptr;}
std::uint32_t slot_store(void* object,bool label){
    for(auto& slot:widget_slots){
        if(slot.handle)continue;
        slot.handle=fn<std::uint32_t(*)(void*,int)>(GcNew)(object,1);
        slot.label=label;slot.asset=0;slot.path[0]=0;
        return slot.handle?std::uint32_t(&slot-widget_slots)+1:0;}
    return 0;}
void slots_release(){
    for(auto& slot:widget_slots){
        if(slot.asset){fn<void(*)(std::uint32_t)>(GcFree)(slot.asset);slot.asset=0;}
        if(slot.handle){fn<void(*)(std::uint32_t)>(GcFree)(slot.handle);slot.handle=0;}}
}
// Log-only: the value type a property takes on this firmware, field by field (offsets
// include the 16-byte object header), and the class's property names. Colours and fonts
// did not render on 13.00 with 12.x's float[4]; this says what they are.
void describe_property(void* klass,const char* cls,const char* name){
    void* prop=klass?fn<void*(*)(void*,const char*)>(ClassProperty)(klass,name):nullptr;
    Method* setter=prop?fn<Method*(*)(void*)>(PropertySetter)(prop):nullptr;
    void* sig=setter?fn<void*(*)(void*)>(MethodSignature)(setter):nullptr;
    void* iter=nullptr;void* type=sig?fn<void*(*)(void*,void**)>(SignatureParams)(sig,&iter):nullptr;
    const char* type_name=type?fn<const char*(*)(void*)>(TypeName)(type):nullptr;
    note("TYPE %s.%s = %s (kind %d)",cls,name,type_name?type_name:"?",type?fn<int(*)(void*)>(TypeKind)(type):-1);
    void* k=type?fn<void*(*)(void*)>(ClassFromType)(type):nullptr;
    void* fields=nullptr;
    for(int i=0;k&&i<16;i++){
        void* f=fn<void*(*)(void*,void**)>(ClassFields)(k,&fields);if(!f)break;
        void* ft=fn<void*(*)(void*)>(FieldType)(f);
        const char* fname=fn<const char*(*)(void*)>(FieldName)(f);
        const char* ftype=ft?fn<const char*(*)(void*)>(TypeName)(ft):nullptr;
        note("TYPE   field %s : %s @%u",fname?fname:"?",ftype?ftype:"?",fn<unsigned(*)(void*)>(FieldOffset)(f));}
}
void describe_properties(void* klass,const char* cls){
    char line[900];int at=std::snprintf(line,sizeof line,"PROPS %s:",cls);
    void* iter=nullptr;
    for(int i=0;klass&&i<120;i++){
        void* p=fn<void*(*)(void*,void**)>(ClassProperties)(klass,&iter);if(!p)break;
        const char* n=fn<const char*(*)(void*)>(PropertyName)(p);
        if(n&&at>0&&at<int(sizeof line)-40)at+=std::snprintf(line+at,sizeof line-at," %s",n);}
    note("%s",line);
}
void describe_types(){
    describe_property(class_panel,"Panel","BackgroundColor");
    describe_property(class_label,"Label","TextColor");
    describe_property(class_label,"Label","Font");
    describe_property(class_widget,"Widget","Opacity");
    describe_properties(class_widget,"Widget");
    describe_properties(class_panel,"Panel");
    describe_properties(class_label,"Label");
}
void* engine_add_panel(void*,const oui::Rect* r,const oui::Color* c){
    hook_diag::Scope diagnostic(hook_diag::add_panel);
    void* root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
    if(!root||!r)return nullptr;
    hook_diag::stage(hook_diag::add_panel,2); // allocation / properties
    void* panel=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_panel);
    if(!panel)return nullptr;
    fn<void(*)(void*)>(ObjectInit)(panel);
    int passive=0,shown=1;
    if(!prop_set_int(class_panel,panel,"Focusable",passive)||
       !prop_set_float(class_panel,panel,"X",r->x)||
       !prop_set_float(class_panel,panel,"Y",r->y)||
       !prop_set_float(class_panel,panel,"Width",r->w)||
       !prop_set_float(class_panel,panel,"Height",r->h)||
       !prop_set_int(class_panel,panel,"Visible",shown)){note("UI panel props failed");return nullptr;}
    // Alpha inside the colour (Opacity would fade the children too).
    no_skin(class_panel,panel);
    UiColor back=ui_color(*c);
    (void)prop_set(class_panel,panel,"BackgroundColor",&back);
    hook_diag::stage(hook_diag::add_panel,3); // attach
    if(!append_child(root,panel)){note("UI panel attach failed");return nullptr;}
    std::uint32_t id=slot_store(panel,false);
    return id?reinterpret_cast<void*>(std::uintptr_t(id)):nullptr;}
// Kabuki's 12.x label recipe (Font and TextColor were left out of the first 13.00 runs):
// a UIFont value built with its (size, style, weight) constructor and set unboxed, the
// text colour as float[4], and the system theme's colours off. A missing property only
// logs (prop_set), the label stays.
std::atomic<unsigned> font_failures{0};
void style_label(void* label,float height,int weight=0){
    if(void* boxed=method_font_ctor?fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_font):nullptr){
        std::uint32_t pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(boxed,1);
        void* font=pin?fn<void*(*)(void*)>(ObjectUnbox)(fn<void*(*)(std::uint32_t)>(GcTarget)(pin)):nullptr;
        int size=int(height*0.62f+0.5f),style=0;
        void* args[3]={&size,&style,&weight};void* exception=nullptr;bool ok=false;
        if(font)invoke_ex(method_font_ctor,font,args,ok,&exception);
        if(font&&ok)(void)prop_set(class_label,label,"Font",font);
        else if(font_failures.fetch_add(1)<3)describe_exception("UIFont.ctor",exception);
        if(pin)fn<void(*)(std::uint32_t)>(GcFree)(pin);}
    no_skin(class_label,label);
    UiColor white=ui_color(oui::Color{});
    (void)prop_set(class_label,label,"TextColor",&white);
    int no=0,one=1;
    (void)prop_set_int(class_label,label,"EnableThemedColor",no);
    // On, Text is read as a localisation id: our words drew nothing (Kabuki turns it off).
    (void)prop_set_int(class_label,label,"EnableStringifiedJsonWithId",no);
    (void)prop_set_int(class_label,label,"MaxLineCount",one);
}
// ovl35: a label's text as Mono can take it. mono_string_new refuses ill-formed UTF-8 (the label then
// kept its old text); such text is cleaned by src/utf8_safe.h's rule (a cut character dropped, any
// other bad byte '?') and the first few are noted. UI thread only (the static buffer).
// ovl37: then src/glyph_cover.h's fallback for code points the PS5 system fonts cannot draw (a fancy
// letter becomes its plain one, an undrawn combining mark goes, anything else is a white square), and
// the first 16 different such code points are noted in overlay-worker.log ("GLYPH U+1D4DC ...").
std::atomic<unsigned> label_text_cleaned{0};
unsigned glyph_noted=0;uint32_t glyph_seen[16]{}; // UI thread only
const char* label_text(const char* text){
    if(!text)return text;
    const char* t=text;
    if(!utf8_valid(text)){
        static char clean[8192];
        utf8_copy(clean,sizeof clean,text,sizeof clean-1,0);
        if(label_text_cleaned.fetch_add(1,std::memory_order_relaxed)<3)note("UI label text was not UTF-8: cleaned");
        t=clean;}
    const unsigned char* p=reinterpret_cast<const unsigned char*>(t);
    while(*p&&*p<0x80)++p;
    if(!*p)return t; // ASCII: every font draws it
    static char shown[8192];glyph_report rep{};
    glyph_fallback(shown,sizeof shown,t,&rep);
    if(rep.first&&glyph_noted<16){
        bool seen=false;for(unsigned i=0;i<glyph_noted;i++)seen|=glyph_seen[i]==rep.first;
        if(!seen){glyph_seen[glyph_noted++]=rep.first;
            note("GLYPH U+%04X is in no PS5 system font: label had %u replaced, %u shown as a box, %u marks dropped",
                 unsigned(rep.first),rep.mapped,rep.boxed,rep.dropped);}}
    return shown;
}
void* engine_add_label(void*,void* parent,const oui::Rect* r,const char* text){
    hook_diag::Scope diagnostic(hook_diag::add_label);
    void* owner=parent?slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(parent)))
                      :(scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr);
    if(!owner||!r||!text)return nullptr;
    hook_diag::stage(hook_diag::add_label,2); // allocation / properties / text
    void* label=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_label);
    if(!label)return nullptr;
    fn<void(*)(void*)>(ObjectInit)(label);
    int passive=0,shown=1;
    style_label(label,r->h);
    if(!prop_set_int(class_label,label,"Focusable",passive)||
       !prop_set_float(class_label,label,"X",r->x)||
       !prop_set_float(class_label,label,"Y",r->y)||
       !prop_set_float(class_label,label,"Width",r->w)||
       !prop_set_float(class_label,label,"Height",r->h)||
       !prop_set_int(class_label,label,"Visible",shown)||
       !prop_set(class_label,label,"Text",fn<void*(*)(void*,const char*)>(StringNew)(domain,label_text(text)))){
        note("UI label props failed");return nullptr;}
    hook_diag::stage(hook_diag::add_label,3); // attach
    if(!append_child(owner,label)){note("UI label attach failed");return nullptr;}
    std::uint32_t id=slot_store(label,true);
    return id?reinterpret_cast<void*>(std::uintptr_t(id)):nullptr;}
bool engine_set_text(void*,void* widget,const char* text){
    hook_diag::Scope diagnostic(hook_diag::set_text);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!label||!text)return false;
    hook_diag::stage(hook_diag::set_text,2); // Mono string allocation
    void* value=fn<void*(*)(void*,const char*)>(StringNew)(domain,label_text(text));
    hook_diag::stage(hook_diag::set_text,3); // managed Text setter
    return prop_set(class_label,label,"Text",value);}
bool engine_set_visible(void*,void* widget,bool show){
    hook_diag::Scope diagnostic(hook_diag::set_visible);
    int state=show?1:0;
    if(!widget){
        void* root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
        return root&&prop_set_int(class_widget,root,"Visible",state);}
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!object)return false;
    void* type=fn<void*(*)(void*)>(ObjectClass)(object);
    return type&&prop_set_int(type,object,"Visible",state);}
bool engine_set_color(void*,void* panel,const oui::Color* c){
    hook_diag::Scope diagnostic(hook_diag::set_color);
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(panel)));
    if(!object||!c)return false;
    UiColor back=ui_color(*c);
    return prop_set(class_panel,object,"BackgroundColor",&back);}
float engine_screen_w(void*){
    hook_diag::Scope diagnostic(hook_diag::screen_w);return ui_screen_w;}
float engine_screen_h(void*){
    hook_diag::Scope diagnostic(hook_diag::screen_h);return ui_screen_h;}
// ---- ShellUI's own controller focus (13.60) ------------------------------------------------
// Ported from Booskazed/ps5-discord 42916fe + 7313737 (GPL-3.0-or-later), reduced to what the fix
// needs (the METHOD/FIELD/TYPEDESC dumps and the focus test stay in the lab branch).
// On 13.60 sceLncUtilSetControllerFocus and the impose flag answer 0 and change nothing: with the
// panel open the game, the Discord app or the home menu behind it still got the buttons. The panel
// now also takes the controller the way ShellUI itself does:
// - other processes (a game, the Discord app): LayerManager.s_processFocusController (a static
//   read).SetControllerFocus(ShellUI's app id), which also drives ShellUI's HID focus; given back
//   with LayerManager.ForceUpdateControllerFocus(), ShellUI's own choice again;
// - ShellUI's own scenes (home menu, Control Center): PUI Application.SuspendInputEvents() and
//   ResumeInputEvents(); the panel keeps reading GamePad.GetData through the pad hook.
// Each managed method is kept only with the signature it was read with, and only in pairs (a
// suspend that cannot be resumed would leave the home menu deaf). focus-mode.bin (8 bytes, in the
// worker's folder) picks them without a rebuild: bit 0 the controller focus, bit 1 the input
// events; no file: both; 0: neither (the 13.00 path alone). OVERLAY_MANAGED_FOCUS=0 compiles both
// out. Without mono_class_vtable / mono_field_static_get_value (optional, protocol 14) only the
// input-event half and the 13.00 path remain.
#ifndef OVERLAY_MANAGED_FOCUS
#define OVERLAY_MANAGED_FOCUS 1
#endif
constexpr int kind_boolean=0x02;
void* class_layer_manager=nullptr;
void* class_shell_app_manager=nullptr;
Method* method_pfc_set_controller=nullptr;
Method* method_lm_force_controller=nullptr;
Method* method_app_suspend_input=nullptr;
Method* method_app_resume_input=nullptr;
Method* method_app_focus_scene=nullptr;
Method* method_scene_input_locked=nullptr;
bool managed_focus_held=false,input_suspended=false; // the thread that holds (UI; worker at teardown)
bool can_read_statics(){return request.functions[ClassVtable]&&request.functions[FieldStaticGetValue];}
// A static field's value into out (an int or enum: 4 bytes; an object reference: a pointer).
bool static_read(void* klass,const char* name,void* out){
    if(!klass||!out||!can_read_statics())return false;void* iter=nullptr;
    for(int i=0;i<300;i++){
        void* f=fn<void*(*)(void*,void**)>(ClassFields)(klass,&iter);if(!f)return false;
        const char* n=fn<const char*(*)(void*)>(FieldName)(f);if(!n||std::strcmp(n,name))continue;
        void* vt=fn<void*(*)(void*,void*)>(ClassVtable)(domain,klass);if(!vt)return false;
        fn<void(*)(void*,void*,void*)>(FieldStaticGetValue)(vt,f,out);return true;}
    return false;
}
bool static_int(void* klass,const char* name,int* out){
    int v=0;if(!static_read(klass,name,&v))return false;*out=v;return true;}
std::uint64_t focus_mode(){
    std::uint64_t m=3;(void)read_file(worker_dir,"focus-mode.bin",m);
    return OVERLAY_MANAGED_FOCUS?m:0;}
void* application_object(){return app_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(app_handle):nullptr;}
bool invoke_logged(const char* what,Method* m,void* instance,void** args){
    if(!m)return false;
    void* exception=nullptr;bool ok=false;invoke_ex(m,instance,args,ok,&exception);
    if(!ok)describe_exception(what,exception);
    return ok;
}
// ui: on ShellUI's UI thread, where the focused scene's InputLocked can be asked too.
void log_focus_state(const char* when,bool ui=true){
    if(!class_layer_manager)return;
    int locked=-1;
    if(ui){
        void* app=application_object();void* exception=nullptr;bool ok=false;void* scene=nullptr;
        if(app&&method_app_focus_scene){scene=invoke_ex(method_app_focus_scene,app,nullptr,ok,&exception);if(!ok)scene=nullptr;}
        if(scene&&method_scene_input_locked){exception=nullptr;
            void* r=invoke_ex(method_scene_input_locked,scene,nullptr,ok,&exception);
            void* v=ok&&r?fn<void*(*)(void*)>(ObjectUnbox)(r):nullptr;
            if(v)locked=*static_cast<unsigned char*>(v)?1:0;}}
    int app=-1,controller=-1,layer=-1,last_layer=-1,shell_layer=-1,shell_layer_app=-1;
    static_int(class_layer_manager,"s_lastFocusedApplicationId",&app);
    static_int(class_layer_manager,"s_lastControllerFocusedApplicationId",&controller);
    static_int(class_layer_manager,"s_curFocusLayer",&layer);
    static_int(class_layer_manager,"s_lastFocusLayer",&last_layer);
    static_int(class_shell_app_manager,"s_focusLayer",&shell_layer);
    static_int(class_shell_app_manager,"s_focusLayerAppId",&shell_layer_app);
    note("FOCUSSTATE %s app=%x controller=%x layer=%d last_layer=%d shell_layer=%d shell_layer_app=%x pad=%llu locked=%d",
        when,app,controller,layer,last_layer,shell_layer,shell_layer_app,(unsigned long long)pad_polls.load(),locked);
}
// Once, with the widget classes (resolve_update_methods). Nothing is invoked here.
void resolve_focus_api(void* pui){
    void* app_img=image("/system_ex/common_ex/lib/Sce.Vsh.ShellUI.AppSystem.dll");
    auto klass=[](void* img,const char* ns,const char* name)->void*{
        return img?fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(img,ns,name):nullptr;};
    auto from=[](void* k,const char* name,int count)->Method*{
        return k?fn<Method*(*)(void*,const char*,int)>(MethodFromName)(k,name,count):nullptr;};
    auto checked=[](Method* m,bool instance,unsigned count,int ret)->Method*{return m&&signature(m,instance,count,ret)?m:nullptr;};
    class_layer_manager=klass(app_img,"Sce.Vsh.ShellUI.AppSystem","LayerManager");
    class_shell_app_manager=klass(app_img,"Sce.Vsh.ShellUI.AppSystem","ShellAppManager");
    void* pfc=klass(app_img,"Sce.Vsh.ShellUI.AppSystem","ProcessFocusController");
    method_pfc_set_controller=checked(from(pfc,"SetControllerFocus",1),true,1,kind_void);
    method_lm_force_controller=checked(from(class_layer_manager,"ForceUpdateControllerFocus",0),false,0,kind_void);
    method_app_suspend_input=checked(from(class_application,"SuspendInputEvents",0),true,0,kind_void);
    method_app_resume_input=checked(from(class_application,"ResumeInputEvents",0),true,0,kind_void);
    method_app_focus_scene=checked(from(class_application,"get_FocusActiveScene",0),true,0,kind_class);
    void* scene_base=klass(pui,"Sce.PlayStation.PUI","SceneBase");
    method_scene_input_locked=checked(from(scene_base,"get_InputLocked",0),true,0,kind_boolean);
    // Only in pairs: taken and never given back is worse than not taken.
    if(!method_pfc_set_controller||!method_lm_force_controller||!can_read_statics())
        method_pfc_set_controller=method_lm_force_controller=nullptr;
    if(!method_app_suspend_input||!method_app_resume_input)method_app_suspend_input=method_app_resume_input=nullptr;
    note("FOCUSAPI statics=%d pfc_set=%p force=%p suspend=%p resume=%p focus_scene=%p locked=%p mode=%llu",
        int(can_read_statics()),method_pfc_set_controller,method_lm_force_controller,method_app_suspend_input,
        method_app_resume_input,method_app_focus_scene,method_scene_input_locked,(unsigned long long)focus_mode());
    olog("FOCUS api controller=%s input_events=%s (focus-mode.bin=%llu)",method_pfc_set_controller?"yes":"no",
        method_app_suspend_input?"yes":"no",(unsigned long long)focus_mode());
    log_focus_state("start",false);
}
void take_focus_managed(){
    const std::uint64_t mode=focus_mode();
    void* pfc=nullptr;
    if((mode&1)&&method_pfc_set_controller&&request.shell_app>0&&
       static_read(class_layer_manager,"s_processFocusController",&pfc)&&pfc){
        int id=request.shell_app;void* args[1]={&id};
        managed_focus_held=invoke_logged("ProcessFocusController.SetControllerFocus",method_pfc_set_controller,pfc,args);}
    void* app=application_object();
    if((mode&2)&&app&&!input_suspended)
        input_suspended=invoke_logged("Application.SuspendInputEvents",method_app_suspend_input,app,nullptr);
    note("HOLD managed mode=%llu pfc=%p controller=%d input_suspended=%d",(unsigned long long)mode,pfc,
        int(managed_focus_held),int(input_suspended));
}
void give_focus_managed(){
    if(input_suspended){
        void* app=application_object();
        if(app&&invoke_logged("Application.ResumeInputEvents",method_app_resume_input,app,nullptr))input_suspended=false;}
    if(managed_focus_held){
        invoke_logged("LayerManager.ForceUpdateControllerFocus",method_lm_force_controller,nullptr,nullptr);
        managed_focus_held=false;}
    note("RELEASE managed input_suspended=%d",int(input_suspended));
    if(input_suspended)olog("FOCUS ResumeInputEvents failed: ShellUI's menus stay deaf until a retry works");
}
// ---- Route selection with verification (focus_route.hpp) --------------------------------------
// The LayerManager / SuspendInputEvents technique above is Booskazed's (ps5-discord, community
// branch, overlay/src/core/worker.cpp take_focus_managed / give_focus_managed, published there
// first; not ours). What is added here: the route is chosen at run time and judged by whether
// the panel actually receives presses, because on 13.60 sceLncUtilSetControllerFocus answers 0
// and changes nothing. LayerManager first when it resolved; LncUtil first instead with bit 2 of
// focus-mode.bin (4); whichever fails its call, or shows no new press within 2.5 s, gets the
// other ADDED (both = the behaviour before this change). Every step is in overlay.log as
// "FOCUS ..." lines: route, return values, LayerManager's own record, presses observed.
focus::Router focus_router;                    // UI thread only
std::atomic<std::uint64_t> focus_edges{0};     // pad hook: new presses while the panel holds
std::atomic<std::uint32_t> focus_take_mask{0}; // buttons held when a route was taken (not presses)
std::atomic<std::uint32_t> focus_prev_buttons{0};
bool managed_route_available(){
    return (focus_mode()&1)&&method_pfc_set_controller&&request.shell_app>0;}
bool lnc_route_available(){return request.functions[SetControllerFocus]&&request.shell_app>0;}
// Takes one route now and tells the router what the calls answered.
void engage_route(focus::Route r,const char* why){
    const std::uint64_t now=now_ms();
    focus_take_mask.store(last_buttons.load(std::memory_order_relaxed),std::memory_order_relaxed);
    bool ok=false;int state=-1;int rc=0;int recorded=-1;
    if(r==focus::Route::managed){
        take_focus_managed();
        ok=managed_focus_held;rc=ok?0:-1; // the controller half; the input-event half is logged
        // ShellUI's own record of who has the controller, logged only: it may update after this
        // frame, and acting on it could credit the wrong route. Presses decide.
        if(static_int(class_layer_manager,"s_lastControllerFocusedApplicationId",&recorded))
            state=recorded==request.shell_app?1:0;
    }else if(r==focus::Route::lnc){
        rc=fn<int(*)(int)>(SetControllerFocus)(request.shell_app);ok=rc==0;
    }
    focus_router.taken(r,ok,-1,focus_edges.load(),now);
    olog("FOCUS route=%s (%s) rc=%x call_ok=%d controller=%d input_suspended=%d layermanager_record=%x state=%d presses=%llu",
        focus::route_name(r),why,unsigned(rc),int(ok),int(managed_focus_held),int(input_suspended),unsigned(recorded),state,
        (unsigned long long)focus_edges.load());
}
void hold_game(){
    if(holding.load()||(!request.functions[SetControllerFocus]&&!method_pfc_set_controller))return;
    int app=request.functions[RunningBigApp]?fn<int(*)()>(RunningBigApp)():-1;
    int impose=request.functions[SetImposeStatus]?fn<int(*)(int)>(SetImposeStatus)(1):-1;
    const bool managed_ok=managed_route_available(),lnc_ok=lnc_route_available();
    const bool lnc_first=(focus_mode()&4)!=0;
    focus_router.hold(focus_edges.load());
    const focus::Route first=focus_router.first(managed_ok,lnc_ok,lnc_first);
    note("HOLD game=%x shell=%x impose=%x first=%s",app,unsigned(request.shell_app),impose,focus::route_name(first));
    olog("FOCUS take game=%x shell=%x impose=%x managed_api=%d lnc_api=%d mode=%llu preferred=%s suspect_managed=%d suspect_lnc=%d -> %s",
        app,unsigned(request.shell_app),impose,int(managed_ok),int(lnc_ok),(unsigned long long)focus_mode(),
        focus::route_name(focus_router.preferred()),int(focus_router.suspect(focus::Route::managed)),
        int(focus_router.suspect(focus::Route::lnc)),focus::route_name(first));
    if(first!=focus::Route::none)engage_route(first,"first");
    // ShellUI's own scenes (home menu): the input-event half rides along with LncUtil too.
    if(first==focus::Route::lnc&&(focus_mode()&2)&&!input_suspended){
        void* a=application_object();
        if(a)input_suspended=invoke_logged("Application.SuspendInputEvents",method_app_suspend_input,a,nullptr);}
    log_focus_state("hold");
    resume_retries=0;ignored_presses=0;escape_requested.store(false);
    if(!text_changed_ms.load(std::memory_order_relaxed))text_changed_ms.store(now_ms(),std::memory_order_relaxed);
    game_app.store(app);last_input_ms.store(now_ms());holding.store(true);
}
// UI thread, every update while the panel holds: verification and fallback.
void focus_route_tick(){
    if(!holding.load())return;
    const bool was_verified=focus_router.verified(),was_exhausted=focus_router.exhausted();
    const focus::Route current=focus_router.current();
    const focus::Route add=focus_router.tick(focus_edges.load(),now_ms(),managed_route_available(),lnc_route_available());
    if(!was_verified&&focus_router.verified())
        olog("FOCUS verified route=%s: the panel saw a press %llu ms after the take (presses=%llu)",
            focus::route_name(current),(unsigned long long)focus_router.verified_after(),(unsigned long long)focus_edges.load());
    if(add!=focus::Route::none){
        olog("FOCUS fallback: %s %s -> adding %s",focus::route_name(current),
            focus_router.failed_call()?"call failed or LayerManager's record disagrees":"returned OK but no press reached the panel in 2500 ms",
            focus::route_name(add));
        engage_route(add,"fallback");log_focus_state("fallback");}
    if(!was_exhausted&&focus_router.exhausted()){
        olog("FOCUS no route verified: layermanager engaged=%d lncutil engaged=%d presses=%llu pad_polls=%llu (the player may simply not have pressed)",
            int(focus_router.engaged(focus::Route::managed)),int(focus_router.engaged(focus::Route::lnc)),
            (unsigned long long)focus_edges.load(),(unsigned long long)pad_polls.load());
        log_focus_state("exhausted");}
}
// ui: false only from the worker's own thread at teardown (the UI thread usually released first).
void release_game(const char* why,bool ui=true){
    if(!holding.exchange(false))return;
    int app=game_app.load();
    int focus=app>0&&request.functions[SetControllerFocus]?fn<int(*)(int)>(SetControllerFocus)(app):-1;
    int impose=request.functions[SetImposeStatus]?fn<int(*)(int)>(SetImposeStatus)(0):-1;
    note("RELEASE (%s) game=%x focus=%x impose=%x",why,app,focus,impose);
    give_focus_managed();
    log_focus_state("release",ui);
    olog("FOCUS give (%s) game=%x lnc=%x input_suspended=%d routes=%s%s verified=%d presses=%llu",why,app,focus,
        int(input_suspended),focus_router.engaged(focus::Route::managed)?"layermanager ":"",
        focus_router.engaged(focus::Route::lnc)?"lncutil":"",int(focus_router.verified()),(unsigned long long)focus_edges.load());
    focus_router.released();
}
// Closing the panel with a button still held (the press that closed it) would hand that button to
// the game or menu the moment the controller goes back: the release waits until no button is held
// (pad hook's last_buttons), at most 1.5 s. update_hook does it, on the UI thread.
constexpr std::uint64_t release_wait_ms=1500;
std::atomic<bool> release_pending{false};
std::atomic<std::uint64_t> release_pending_since{0};
#ifndef OVERLAY_APP_LAB
// UI thread, while holding: why the hold must end now, or nullptr. now is the existing clock read.
const char* forced_release_reason(std::uint64_t now){
    hook_diag::last_upd_ms.store(now,std::memory_order_relaxed);
    if(escape_requested.exchange(false,std::memory_order_acq_rel))return "escape";
    if(now-last_input_ms.load()>hold_idle_ms)return "idle";
    const std::uint64_t fed=text_changed_ms.load(std::memory_order_relaxed);
    if(fed&&now>fed&&now-fed>core_stale_ms)return "core-stale";
    return nullptr;
}
#endif
// Worker thread (run(), every 200 ms): ShellUI's Update has not run for ui_stall_ms while the panel
// holds the controller. Gives back what plain system calls can (LncUtil focus to the game, the impose
// flag), as teardown does; the LayerManager / input-event half is Mono and waits for the UI thread
// (managed_release_due). On 13.60 the LncUtil call is known to change nothing, so this is a partial
// remedy there. True when it released.
std::uint64_t watch_updates=0,watch_since=0; // worker thread only
bool ui_stall_watchdog(std::uint64_t now){
    const std::uint64_t u=updates.load(std::memory_order_relaxed);
    if(u!=watch_updates||!holding.load()){watch_updates=u;watch_since=now;return false;}
    if(now-watch_since<ui_stall_ms)return false;
    watch_since=now;
    if(!holding.exchange(false))return false;
    capture.store(false);release_pending.store(false);
    const int app=game_app.load();
    const int focus=app>0&&request.functions[SetControllerFocus]?fn<int(*)(int)>(SetControllerFocus)(app):-1;
    const int impose=request.functions[SetImposeStatus]?fn<int(*)(int)>(SetImposeStatus)(0):-1;
    managed_release_due.store(true,std::memory_order_release);
    note("WATCHDOG release game=%x focus=%x impose=%x",app,focus,impose);
    olog("WATCHDOG ShellUI Update did not run for %llu ms while the panel held the controller: gave it back "
         "(lnc=%x impose=%x); the LayerManager/input-event half waits for the UI thread",
         (unsigned long long)ui_stall_ms,unsigned(focus),unsigned(impose));
    return true;
}
bool engine_set_capture(void*,bool on){
    hook_diag::Scope diagnostic(hook_diag::set_capture);
    clear_deferred_down();
    if(on)repeat_reset.store(true,std::memory_order_release);
    if(on&&!capture.load(std::memory_order_relaxed))pending_down.store(0,std::memory_order_relaxed);
    const bool was=capture.exchange(on,std::memory_order_acq_rel);
    if(was!=on)olog("PANEL %s",on?"open":"close");
    hook_diag::stage(hook_diag::set_capture,2); // focus / impose
    if(on){release_pending.store(false);hold_game();}
    else if(holding.load()&&last_buttons.load(std::memory_order_relaxed)){
        release_pending_since.store(now_ms());release_pending.store(true);}
    else release_game("closed");
    return true;}
bool engine_set_mute_chord(void*,std::uint32_t mask){
    hook_diag::Scope diagnostic(hook_diag::set_mute_chord);
    mask&=0xfffffu;
    if(mute_buttons.exchange(mask)!=mask){
        for(auto& s:mute_since)s.store(0);for(auto& f:mute_fired)f.store(false);
        note("MUTECHORD mask=%x",mask);olog("MUTE chord set to 0x%x%s",mask,mask&&(mask&(mask-1))?"":" (off)");}
    return true;}
bool engine_send(void*,const char* text){
    hook_diag::Scope diagnostic(hook_diag::send);
    if(!text)return false;
    Command c;c.seq=now_ms()*64+(++command_seq%64); // grows across runs too
    std::snprintf(c.text,sizeof c.text,"%s",text);
    note("COMMAND %s",c.text);
    hook_diag::stage(hook_diag::send,2); // existing command write
    const bool ok=write_file(worker_dir,"cmd.bin",c);
    olog("CMD %s seq=%llu%s",c.text,(unsigned long long)c.seq,ok?"":" (cmd.bin write FAILED)");
    return ok;}
// The panel's own overlay.log line (Builder::log): no cmd.bin, the core never sees it.
bool engine_log(void*,const char* line){
    if(!line||!*line)return false;
    olog("APP %.200s",line);
    return true;}
// A label's text width in px (PUI lays it out from the font), or -1 when it cannot say.
float engine_text_width(void*,void* widget){
    hook_diag::Scope diagnostic(hook_diag::text_width);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!label||!method_text_width)return -1;
    bool ok=false;void* exception=nullptr;void* boxed=invoke_ex(method_text_width,label,nullptr,ok,&exception);
    if(!ok){describe_exception("GetTextWidth",exception);return -1;}
    void* v=boxed?fn<void*(*)(void*)>(ObjectUnbox)(boxed):nullptr;
    float w=-1;if(v)std::memcpy(&w,v,4);
    static int logged=0;if(logged<8){logged++;note("TEXT width=%.1f",w);}
    return w;}
bool engine_send_text(void*,const char* text,const char* channel){
    hook_diag::Scope diagnostic(hook_diag::send_text);
    static Outbox box; // UI thread only; 8 KB stays off the stack
    const std::size_t n=text?std::strlen(text):0,c=channel?std::strlen(channel):0;
    if(!n||n>=sizeof box.text||c>=sizeof box.channel)return false;
    box.seq=now_ms()*64+(++command_seq%64);box.len=std::uint32_t(n);
    std::memset(box.channel,0,sizeof box.channel);if(c)std::memcpy(box.channel,channel,c);
    std::memset(box.text,0,sizeof box.text);std::memcpy(box.text,text,n);
    note("SEND %u bytes",box.len);
    hook_diag::stage(hook_diag::send_text,2); // existing outbox write
    return write_file(worker_dir,"send.bin",box);}
// Kabuki's picture recipe: an ImageBox whose Image is an ImageAsset made from "file://path".
WidgetSlot* slot_of(void* widget){
    auto index=static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget));
    return index&&index<=widget_limit&&widget_slots[index-1].handle?&widget_slots[index-1]:nullptr;}
bool engine_set_image(void*,void* widget,const char* path){
    hook_diag::Scope diagnostic(hook_diag::set_image);
    WidgetSlot* slot=slot_of(widget);void* box=slot?slot_object(std::uint32_t(slot-widget_slots)+1):nullptr;
    if(!box||!path||!class_asset||!method_asset_ctor)return false;
    if(!std::strcmp(slot->path,path))return true;
    void* asset=nullptr;std::uint32_t pin=0;
    if(path[0]&&access(path,R_OK)==0){
        char uri[200];std::snprintf(uri,sizeof uri,"file://%s",path);
        void* text=fn<void*(*)(void*,const char*)>(StringNew)(domain,uri);
        asset=text?fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_asset):nullptr;
        pin=asset?fn<std::uint32_t(*)(void*,int)>(GcNew)(asset,1):0;
        void* args[1]={text};void* exception=nullptr;bool ok=false;
        if(pin)invoke_ex(method_asset_ctor,fn<void*(*)(std::uint32_t)>(GcTarget)(pin),args,ok,&exception);
        if(!pin||!ok){describe_exception("ImageAsset",exception);if(pin)fn<void(*)(std::uint32_t)>(GcFree)(pin);return false;}
        asset=fn<void*(*)(std::uint32_t)>(GcTarget)(pin);}
    if(!prop_set(class_image,box,"Image",asset)){if(pin)fn<void(*)(std::uint32_t)>(GcFree)(pin);return false;}
    if(slot->asset)fn<void(*)(std::uint32_t)>(GcFree)(slot->asset);
    slot->asset=pin;std::snprintf(slot->path,sizeof slot->path,"%s",path);
    return true;}
void* engine_add_image(void*,const oui::Rect* r,const char* path){
    hook_diag::Scope diagnostic(hook_diag::add_image);
    void* root=scene_root_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_root_handle):nullptr;
    if(!root||!r||!class_image||!class_asset)return nullptr;
    void* box=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_image);
    if(!box)return nullptr;
    fn<void(*)(void*)>(ObjectInit)(box);
    int no=0,shown=1,stretch=1;
    if(!prop_set_int(class_image,box,"Focusable",no)||
       !prop_set_float(class_image,box,"X",r->x)||!prop_set_float(class_image,box,"Y",r->y)||
       !prop_set_float(class_image,box,"Width",r->w)||!prop_set_float(class_image,box,"Height",r->h)||
       !prop_set_int(class_image,box,"Visible",shown)){note("UI image props failed");return nullptr;}
    (void)prop_set_int(class_image,box,"DisposeImageOutOfScreen",no);
    (void)prop_set_int(class_image,box,"ImageScaleType",stretch);
    no_skin(class_image,box);
    if(!append_child(root,box)){note("UI image attach failed");return nullptr;}
    std::uint32_t id=slot_store(box,false);
    void* widget=id?reinterpret_cast<void*>(std::uintptr_t(id)):nullptr;
    if(widget&&path&&path[0]&&!engine_set_image(nullptr,widget,path))note("UI image %s not shown",path);
    return widget;}
bool engine_set_tint(void*,void* widget,const oui::Color* c){
    hook_diag::Scope diagnostic(hook_diag::set_tint);
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!object||!c||!class_image)return false;
    // Not linear(): PUI draws pictures as stored, so the tint multiplies those values directly
    // (a linear grey 0.235 came out near black on 13.00, coral turned red).
    UiColor tint{c->r,c->g,c->b,c->a,false,{}};
    return prop_set(class_image,object,"FilterColor",&tint);}
bool engine_set_text_style(void*,void* widget,float size,int weight,const oui::Color* c,int align){
    hook_diag::Scope diagnostic(hook_diag::set_text_style);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    if(!label||!c)return false;
    hook_diag::stage(hook_diag::set_text_style,2); // font / managed properties
    style_label(label,size/0.62f,weight);
    UiColor ink=ui_color(*c);
    (void)prop_set(class_label,label,"TextColor",&ink);
    int trim=3;
    (void)prop_set_int(class_label,label,"HorizontalAlignment",align);
    (void)prop_set_int(class_label,label,"TextTrimming",trim);
    return true;}
bool engine_set_text_valign(void*,void* widget,int v){
    hook_diag::Scope diagnostic(hook_diag::set_text_valign);
    void* label=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    return label&&prop_set_int(class_label,label,"VerticalAlignment",v);} // UI2.VerticalAlignment: Top 0, Bottom 1, Center 2
bool engine_set_rect(void*,void* widget,const oui::Rect* r){
    hook_diag::Scope diagnostic(hook_diag::set_rect);
    void* object=slot_object(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(widget)));
    void* type=object?fn<void*(*)(void*)>(ObjectClass)(object):nullptr;
    // The object's own class: Label overrides Y (its baseline), as Kabuki notes.
    hook_diag::stage(hook_diag::set_rect,2); // managed rect setters
    return type&&r&&prop_set_float(type,object,"X",r->x)&&prop_set_float(type,object,"Y",r->y)&&
        prop_set_float(type,object,"Width",r->w)&&prop_set_float(type,object,"Height",r->h);}
bool engine_set_hold(void*,int ms){
    hook_diag::Scope diagnostic(hook_diag::set_hold);
    options_hold_ms.store(std::uint64_t(ms<300?300:ms>1500?1500:ms),std::memory_order_relaxed);return true;}
bool engine_set_open(void*,int mode,std::uint32_t combo){
    hook_diag::Scope diagnostic(hook_diag::set_open);
    const auto mask=oui::open_buttons(mode,combo);
    if(opening_buttons.exchange(mask)!=mask)gesture_release.store(true);
    return true;}
bool engine_set_recording(void*,bool on){
    hook_diag::Scope diagnostic(hook_diag::set_recording);
    clear_deferred_down();
    recording_buttons.store(on,std::memory_order_release);
    gesture_release.store(true,std::memory_order_release);
    gesture_requested.store(false,std::memory_order_release);
    pending_down.store(0,std::memory_order_release);
    return true;}
// Union over controllers: an idle second pad adds nothing, so it cannot reset the recorder.
// A pad not polled for 250 ms (disconnected mid-hold) no longer counts.
std::uint32_t engine_held_buttons(void*){
    hook_diag::Scope diagnostic(hook_diag::held_buttons);
    std::uint32_t held=0;const std::uint64_t now=now_ms();
    for(int i=0;i<8;i++)
        {const std::uint64_t at=held_at[i].load(std::memory_order_relaxed); // newer than now (race) = fresh
         if(at&&(at>=now||now-at<250))held|=held_by_pad[i].load(std::memory_order_relaxed);}
    return held;}
std::uint64_t engine_now_ms(void*){
    hook_diag::Scope diagnostic(hook_diag::now_ms);return now_ms();}
constexpr oui::Builder::Vt engine_vt{
    engine_add_panel,engine_add_label,engine_set_text,engine_set_visible,engine_set_color,
    engine_screen_w,engine_screen_h,engine_set_capture,engine_send,
    engine_add_image,engine_set_image,engine_set_tint,engine_set_text_style,engine_set_rect,engine_set_hold,engine_send_text,engine_text_width,engine_set_text_valign,engine_set_open,engine_set_recording,engine_held_buttons,engine_now_ms,engine_set_mute_chord,engine_log};
oui::Builder ui_builder(){return oui::Builder{&engine_vt,nullptr};}
void refresh_text(){
    char text[text_limit];
    if(load_feed<text_limit>("text.bin",text,sizeof text)&&std::strcmp(text,last_text)){
        std::snprintf(last_text,sizeof last_text,"%s",text);
        text_changed_ms.store(now_ms(),std::memory_order_relaxed);
        oui::Builder b=ui_builder();
        {hook_diag::Scope callback(hook_diag::text_feed);
         hook_diag::stage(hook_diag::text_feed,2); // app state parse + widget updates
         oui::app::on_text(text,b);}
        text_updates.fetch_add(1,std::memory_order_relaxed);}
    // The chat feed, on the same beat, handed over only when it changed.
    static char chat[chat_limit];
    if(load_feed<chat_limit>("chat.bin",chat,sizeof chat)&&std::strcmp(chat,last_chat)){
        std::memcpy(last_chat,chat,std::strlen(chat)+1);
        oui::Builder b=ui_builder();
        {hook_diag::Scope callback(hook_diag::chat_feed);
         hook_diag::stage(hook_diag::chat_feed,2); // chat parse + widget updates
         oui::app::on_chat(chat,b);}}
    // The Voice tab's lists (servers, voice channels, friends in calls), the same way.
    static char lists[lists_limit];
    if(load_feed<lists_limit>("lists.bin",lists,sizeof lists)&&std::strcmp(lists,last_lists)){
        std::memcpy(last_lists,lists,std::strlen(lists)+1);
        oui::Builder b=ui_builder();
        {hook_diag::Scope callback(hook_diag::lists_feed);
         hook_diag::stage(hook_diag::lists_feed,2); // lists parse + widget updates
         oui::app::on_lists(lists,b);}}
}
bool try_create(){
    if(create_attempts.fetch_add(1,std::memory_order_relaxed)>=create_attempt_limit)return false;
    // Kabuki-proven layer: our OWN scene added to Application.RootScene with
    // ScreenRenderOverlay - the Game container scene never renders our widgets.
    void* app=app_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(app_handle):nullptr;
    if(!app){note("WIDGET no application instance yet");return false;}
    void* root_scene=nullptr;
    if(!prop_get_object(class_application,app,"RootScene",&root_scene)){note("WIDGET RootScene missing");return false;}
    std::uint32_t root_pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(root_scene,1);
    void* scene=fn<void*(*)(void*,void*)>(ObjectNew)(domain,class_scene);
    if(!scene||!root_pin){note("WIDGET scene allocation failed");return false;}
    fn<void(*)(void*)>(ObjectInit)(scene);
    std::uint32_t scene_pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(scene,1);
    if(!scene_pin){note("WIDGET scene pin failed");return false;}
    int yes=1,no=0;
    if(!prop_set_int(class_scene,scene,"Focusable",no)||
       !prop_set_int(class_scene,scene,"ScreenFixedTransform",yes)||
       !prop_set_int(class_scene,scene,"ScreenRenderOverlay",yes)){
        note("WIDGET scene flags failed");fn<void(*)(std::uint32_t)>(GcFree)(scene_pin);
        fn<void(*)(std::uint32_t)>(GcFree)(root_pin);return false;}
    void* root=nullptr;
    if(!prop_get_object(class_scene,scene,"RootWidget",&root)){note("WIDGET scene RootWidget missing");        fn<void(*)(std::uint32_t)>(GcFree)(scene_pin);fn<void(*)(std::uint32_t)>(GcFree)(root_pin);return false;}
    std::uint32_t root_widget_pin=fn<std::uint32_t(*)(void*,int)>(GcNew)(root,1);
    if(!root_widget_pin){note("WIDGET root widget pin failed");        fn<void(*)(std::uint32_t)>(GcFree)(scene_pin);fn<void(*)(std::uint32_t)>(GcFree)(root_pin);return false;}
    float screen=0;if(!prop_get_float(class_widget,root,"Width",screen)||screen<=1)screen=1920;
    ui_screen_w=screen;ui_screen_h=1080;
    // Handles publish before the app builds: engine_add_* resolves the scene
    // root through scene_root_handle.
    root_scene_handle=root_pin;scene_handle=scene_pin;scene_root_handle=root_widget_pin;

    // The application builds its UI through the oui API; the engine only
    // provides the scene and the Builder.
    oui::Builder builder=ui_builder();
    bool built;
    {hook_diag::Scope callback(hook_diag::build);built=oui::app::build(builder);}
    if(!built){
        note("WIDGET app build refused");
        slots_release(); // anything the half-built UI created is never published
        fn<void(*)(std::uint32_t)>(GcFree)(root_widget_pin);fn<void(*)(std::uint32_t)>(GcFree)(scene_pin);
        fn<void(*)(std::uint32_t)>(GcFree)(root_pin);
        widgets_created.store(-1,std::memory_order_release);
        return false;}
    // Publish the scene. AddScene lives on the runtime class of the root scene
    // object (inherited), exactly like the reference.
    void* root_class=fn<void*(*)(void*)>(ObjectClass)(root_scene);
    Method* add_scene=method_inherited(root_class,"AddScene",1);
    if(!add_scene){note("WIDGET AddScene method missing");
        slots_release();
        fn<void(*)(std::uint32_t)>(GcFree)(root_widget_pin);fn<void(*)(std::uint32_t)>(GcFree)(scene_pin);
        fn<void(*)(std::uint32_t)>(GcFree)(root_pin);
        widgets_created.store(-1,std::memory_order_release);
        return false;}
    void* scene_args[1];scene_args[0]=scene;void* exception=nullptr;bool ok_invoke=false;
    invoke_ex(add_scene,root_scene,scene_args,ok_invoke,&exception);
    if(!ok_invoke){describe_exception("AddScene",exception);note("WIDGET AddScene failed");
        slots_release();
        fn<void(*)(std::uint32_t)>(GcFree)(root_widget_pin);fn<void(*)(std::uint32_t)>(GcFree)(scene_pin);
        fn<void(*)(std::uint32_t)>(GcFree)(root_pin);
        widgets_created.store(-1,std::memory_order_release);
        return false;}
    removal_requested=false;
    bool appended=false;(void)prop_get_bool(class_scene,scene,"IsAppended",&appended);
    widgets_created.store(1,std::memory_order_release);
    note("WIDGET scene added screen=%.0f appended=%d",screen,appended);
    olog("SCENE added screen=%.0f",screen);
    return true;}
// 0 pending (scene removal queued / still appended), 1 done, -1 error.
// The reference tears the whole scene down via RemoveFromSuperScene and polls
// IsAppended across UI callbacks; per-widget RemoveFromParent cannot finish it.
int remove_widgets(){
    void* scene=scene_handle?fn<void*(*)(std::uint32_t)>(GcTarget)(scene_handle):nullptr;
    if(!scene){note("WIDGET removed (no scene)");return scene_handle?-1:1;}
    bool appended=false;
    if(!prop_get_bool(class_scene,scene,"IsAppended",&appended)){note("WIDGET IsAppended unreadable");return 0;}
    if(appended){
        if(!removal_requested){
            Method* remove=method_inherited(class_scene,"RemoveFromSuperScene",0);
            if(!remove){note("WIDGET RemoveFromSuperScene missing");return -1;}
            void* exception=nullptr;bool ok_invoke=false;
            invoke_ex(remove,scene,nullptr,ok_invoke,&exception);
            if(!ok_invoke){describe_exception("RemoveFromSuperScene",exception);return -1;}
            removal_requested=true;note("WIDGET scene removal requested");}
        return 0;} // still appended: next UI callback re-checks
    slots_release();
    fn<void(*)(std::uint32_t)>(GcFree)(scene_root_handle);scene_root_handle=0;
    fn<void(*)(std::uint32_t)>(GcFree)(scene_handle);scene_handle=0;
    fn<void(*)(std::uint32_t)>(GcFree)(root_scene_handle);root_scene_handle=0;
    if(app_handle){fn<void(*)(std::uint32_t)>(GcFree)(app_handle);app_handle=0;}
    note("WIDGET scene removed and handles freed");
    return 1;
}
void update_hook(Object* instance){
    hook_diag::Scope diagnostic(hook_diag::upd);
    hook_diag::stage(hook_diag::upd,2); // original Update
    Update prior=original.load(std::memory_order_acquire);if(prior)prior(instance);
    hook_diag::stage(hook_diag::upd,3); // original returned
    if(!enabled.load(std::memory_order_acquire))return;
    auto tick=updates.fetch_add(1,std::memory_order_relaxed)+1;
    hook_diag::stage(hook_diag::upd,4); // scene probe
    if(!root_found.load(std::memory_order_acquire)&&scene_attempts.load()<3&&(tick==1||tick==61||tick==121))observe_scene();
    hook_diag::stage(hook_diag::upd,5); // scene probe returned
    if(!draws(request.mode))return;
    // The Update callback's instance IS the Application; pin it once so scene
    // creation can ask it for RootScene (captured before the stop check only
    // while we may still build).
    hook_diag::stage(hook_diag::upd,6); // pin application
    if(!teardown.load(std::memory_order_acquire)&&!app_handle&&instance)
        app_handle=fn<std::uint32_t(*)(void*,int)>(GcNew)(instance,1);
    // Stop is checked first so no new widgets appear after a stop request, even
    // when creation never succeeded.
    hook_diag::stage(hook_diag::upd,7); // removal / teardown
    if(teardown.load(std::memory_order_acquire)){
        // The controller and PUI's input events go back here, on the UI thread, before the
        // worker's own thread gets to it (its release_game is then a no-op).
        if(holding.load()){capture.store(false);release_pending.store(false);release_game("teardown");}
        int state=widget_removed.load(std::memory_order_relaxed);
        // 0: poll every callback (queued removal may take frames). -1 with live
        // scene handles: one bounded retry. 1: done.
        if(state==0){
            int progress=remove_widgets();
            if(progress!=0)widget_removed.store(progress,std::memory_order_release);}
        else if(state==-1&&!cleanup_retry_used&&scene_handle){
            cleanup_retry_used=true;
            widget_removed.store(remove_widgets(),std::memory_order_release);}
        return;}
    if(release_pending.load(std::memory_order_acquire)&&
       (!last_buttons.load(std::memory_order_relaxed)||now_ms()-release_pending_since.load(std::memory_order_relaxed)>release_wait_ms)){
        release_pending.store(false);if(!capture.load())release_game("closed");}
    focus_route_tick();
    if(widgets_created.load(std::memory_order_acquire)<=0){
        if(tick>=create_delay_ticks&&create_attempts.load(std::memory_order_relaxed)<create_attempt_limit){
            hook_diag::stage(hook_diag::upd,8); // widget creation
            if(try_create()&&widgets_created.load()>0){
                hook_diag::stage(hook_diag::upd,9); // initial feeds
                refresh_text();}
            hook_diag::stage(hook_diag::upd,10); // creation/feeds returned
        }
        return;}
    hook_diag::stage(hook_diag::upd,11); // periodic feeds (state parse + UI updates)
    if((tick%text_period_ticks)==0)refresh_text();
    hook_diag::stage(hook_diag::upd,12); // feeds returned / idle watchdog
    oui::Builder builder=ui_builder();
    bool forced_close=false;
#ifndef OVERLAY_APP_LAB
    if(managed_release_due.exchange(false,std::memory_order_acq_rel)){
        // The worker's watchdog gave the controller back while this thread was stalled: finish the
        // release (Mono half) and close the panel, which no longer has the pad.
        forced_close=true;
        give_focus_managed();log_focus_state("watchdog");
        builder.set_recording(false);builder.set_capture(false);
        {hook_diag::Scope callback(hook_diag::gesture);oui::app::on_gesture(oui::Gesture::ForcedClose,builder);}}
    else if(!holding.load()&&input_suspended&&resume_retries<30&&(tick%60)==0){
        ++resume_retries; // a failed ResumeInputEvents must not leave ShellUI's menus deaf
        give_focus_managed();
        olog("FOCUS resume retry %u: input_suspended=%d",resume_retries,int(input_suspended));}
    if(const char* why=holding.load()?forced_release_reason(now_ms()):nullptr){
        // idle: nothing reached us for a while (maybe ShellUI sees no pad without focus); escape:
        // Circle held alone; core-stale: the core stopped feeding us. Close, whatever the app layer does.
        forced_close=true;
        olog("FOCUS forced close (%s) presses the panel ignored this hold: %u",why,ignored_presses);
        release_game(why);
        builder.set_recording(false); // discard queued gestures/input before app callbacks
        builder.set_capture(false);
        {hook_diag::Scope callback(hook_diag::gesture);oui::app::on_gesture(oui::Gesture::ForcedClose,builder);}}
#endif
    hook_diag::stage(hook_diag::upd,13); // app tick / widget updates
    {hook_diag::Scope callback(hook_diag::tick);oui::app::on_tick(tick,builder);}
    hook_diag::stage(hook_diag::upd,14); // tick returned / gesture
    if(gesture_requested.exchange(false,std::memory_order_acq_rel)&&!forced_close){
        {hook_diag::Scope callback(hook_diag::gesture);oui::app::on_gesture(oui::Gesture::Chord,builder);}
        note("GESTURE chords=%u",chords.load());}
    // The mute chord (pad_hook, panel closed): the app sends "mute" and shows the status strip.
    if(mute_requested.exchange(false,std::memory_order_acq_rel)&&!forced_close&&!capture.load()){
        {hook_diag::Scope callback(hook_diag::gesture);oui::app::on_gesture(oui::Gesture::Mute,builder);}
        note("MUTECHORD fired n=%u",mute_chords.load());}
    hook_diag::stage(hook_diag::upd,15); // pad dispatch
    if(capture.load(std::memory_order_acquire)){
        float x=0,y=0;std::uint32_t bx=stick_x.load(std::memory_order_relaxed),by=stick_y.load(std::memory_order_relaxed);
        std::memcpy(&x,&bx,4);std::memcpy(&y,&by,4);
        const std::uint32_t down=pending_down.exchange(0,std::memory_order_acq_rel);
        pad_handled::Counting counting(builder);
        {oui::Builder counted=counting.builder();
         hook_diag::Scope callback(hook_diag::app_pad);
         oui::app::on_pad(down,x,y,counted);}
#ifndef OVERLAY_APP_LAB
        // Only a press the panel handled restarts the hold's idle clock (pad_handled.hpp).
        if(holding.load()){
            const std::uint64_t now=now_ms();
            if(pad_handled::extends_hold(counting.effects(),down,recording_buttons.load(std::memory_order_acquire),now,
                   text_changed_ms.load(std::memory_order_relaxed)))
                last_input_ms.store(now,std::memory_order_relaxed);
            else if(down)++ignored_presses;}
#endif
    }
    hook_diag::stage(hook_diag::upd,16); // pad dispatch returned
}
void note_share(std::uint64_t at){
    std::uint64_t prior=last_share_at.load(std::memory_order_relaxed);
    unsigned n=share_events.fetch_add(1,std::memory_order_relaxed)+1;
    if(prior&&at>=prior&&at-prior<=350)double_presses.fetch_add(1,std::memory_order_relaxed);
    last_share_at.store(at,std::memory_order_relaxed);
    if(n<=5||n%50==0)note("SHARE n=%u delta=%lldms buttons=%x",n,(long long)(prior?at-prior:0),
        last_buttons.load(std::memory_order_relaxed));
}
// Runs on the pad thread; timestamps are explicit for deterministic host tests.
void poll_open_gesture(std::uint32_t buttons,std::uint64_t now,int device=0){
    const int d=pad_slot(device);
    consumed_buttons[d].fetch_and(buttons,std::memory_order_relaxed);
    const auto mask=opening_buttons.load(std::memory_order_relaxed);
    if(recording_buttons.load(std::memory_order_acquire)||gesture_release.load(std::memory_order_acquire)){
        options_since.store(0);options_fired.store(false);
        if(!buttons&&!recording_buttons.load())gesture_release.store(false);
        return;}
    // The whole mute chord held (it holds more than the opening buttons): no opening until it is let go.
    if(const auto mute=mute_mask(mask)){
        if(!capture.load(std::memory_order_acquire)&&(mute&~mask)&&(buttons&mute)==mute)open_blocked[d].store(true);
        if(open_blocked[d].load()){
            if(buttons&mute){options_since.store(0);options_fired.store(false);return;}
            open_blocked[d].store(false);}}
    else open_blocked[d].store(false);
    if((buttons&mask)==mask){
        if(!options_since.load())options_since.store(now);
        else if(now-options_since.load()>=options_hold_ms.load()&&!options_fired.exchange(true)){
            if(capture.load()&&mask!=bit_options){
                deferred_down[d].store(0);consumed_buttons[d].store(mask);
            }
            chords.fetch_add(1);gesture_requested.store(true,std::memory_order_release);}}
    else{options_since.store(0);options_fired.store(false);}
}
// The mute chord, on the pad thread. Never changes the pad data (pad_hook returns it as read): it
// only notes the hold and asks the UI thread to toggle. True when this poll completed a hold.
bool poll_mute_chord(std::uint32_t buttons,std::uint64_t now,int device=0){
    const int d=pad_slot(device);
    const auto open=opening_buttons.load(std::memory_order_relaxed);
    const auto mute=mute_mask(open);
    // The opening buttons win when they are the bigger chord and are all held too.
    const bool held=mute&&!capture.load(std::memory_order_acquire)&&!holding.load(std::memory_order_acquire)&&
        !recording_buttons.load(std::memory_order_acquire)&&(buttons&mute)==mute&&!((buttons&open)==open&&(open&~mute));
    if(!held){mute_since[d].store(0,std::memory_order_relaxed);mute_fired[d].store(false,std::memory_order_relaxed);return false;}
    const auto since=mute_since[d].load(std::memory_order_relaxed);
    if(!since){mute_since[d].store(now?now:1,std::memory_order_relaxed);return false;}
    if(now-since<mute_hold_ms||mute_fired[d].exchange(true))return false;
    const unsigned n=mute_chords.fetch_add(1)+1;mute_requested.store(true,std::memory_order_release);
    olog("MUTE chord held (buttons=0x%x device=%d n=%u); the game still got the presses",buttons,device,n);
    return true;
}
PadData pad_hook(int device){
    hook_diag::Scope diagnostic(hook_diag::pad);
    hook_diag::stage(hook_diag::pad,2); // original GetData / pad read
    PadCall prior=pad_original.load(std::memory_order_acquire);
    PadData data{};
    if(prior)data=prior(device);
    hook_diag::stage(hook_diag::pad,3); // pad read returned
    if(!input_enabled.load(std::memory_order_acquire))return data;
    pad_polls.fetch_add(1,std::memory_order_relaxed);
    // Intercepted is PSM metadata, not a held physical button.
    std::uint32_t buttons=data.buttons&0x7fffffffu;
    last_buttons.store(buttons,std::memory_order_relaxed);
    // Focus verification (focus_route.hpp): a new press while the panel holds the controller. The
    // buttons held at the take (the opening press) leave the mask as they are let go.
    {const std::uint32_t prev=focus_prev_buttons.exchange(buttons,std::memory_order_relaxed);
     const std::uint32_t mask=focus_take_mask.fetch_and(buttons,std::memory_order_relaxed);
     if(holding.load(std::memory_order_relaxed)&&focus::press_edges(buttons,prev,mask))
         focus_edges.fetch_add(1,std::memory_order_relaxed);}
    const int d=pad_slot(device);
    held_by_pad[d].store(buttons,std::memory_order_relaxed);held_at[d].store(now_ms(),std::memory_order_relaxed);
    // The escape: Circle alone, held escape_hold_ms on one controller, while the panel holds.
    if(holding.load(std::memory_order_relaxed)&&buttons==bit_circle){
        const std::uint64_t now=now_ms(),since=circle_since[d].load(std::memory_order_relaxed);
        if(!since)circle_since[d].store(now?now:1,std::memory_order_relaxed);
        else if(now-since>=escape_hold_ms&&!escape_fired[d].exchange(true))
            escape_requested.store(true,std::memory_order_release);
    }else{circle_since[d].store(0,std::memory_order_relaxed);escape_fired[d].store(false,std::memory_order_relaxed);}
    hook_diag::stage(hook_diag::pad,4); // opening gesture
    poll_open_gesture(buttons,now_ms(),device);
    (void)poll_mute_chord(buttons,now_ms(),device); // watch only: data goes back unchanged below
    hook_diag::stage(hook_diag::pad,5); // capture / repeats
    if(capture.load(std::memory_order_acquire)){
        std::uint32_t down=data.down&~(bit_l3|bit_r3);
        const auto mask=opening_buttons.load(std::memory_order_relaxed);
        const bool defer=mask!=bit_options&&!recording_buttons.load()&&!gesture_release.load();
        if(defer){
            down&=~consumed_buttons[d].load();
            deferred_down[d].fetch_or(down&mask&buttons);
            // Deliver each released member once; no repeats while reserved.
            const auto released=deferred_down[d].fetch_and(buttons)&~buttons;
            down=(down&~mask)|released;
        }else deferred_down[d].store(0);
        // Held D-pad, Square, L1 and R1 repeat, as in the system's own menus and keyboard:
        // after 350 ms, every 60 ms. Per controller (the hook is called per device).
        {constexpr std::uint32_t repeat=0x1|0x2|0x4|0x8|0x10|0x400|0x800;
         static std::uint64_t held[8][12],last[8][12];
         const std::uint64_t now=now_ms();
         if(repeat_reset.exchange(false,std::memory_order_acq_rel)){std::memset(held,0,sizeof held);std::memset(last,0,sizeof last);}
         for(int i=0;i<12;i++){const std::uint32_t bit=1u<<i;if(!(repeat&bit)||(defer&&(mask&bit)))continue;
             if(!(buttons&bit)){held[d][i]=0;continue;}
             if(!held[d][i]){held[d][i]=last[d][i]=now;continue;}
             if(now-held[d][i]>=350&&now-last[d][i]>=60){last[d][i]=now;down|=bit|oui::app::kPadRepeat;}}}
        if(down){
            // The hold's idle clock is not restarted here: the UI thread does, for presses the
            // panel handled (pad_handled.hpp, update_hook).
            pending_down.fetch_or(down,std::memory_order_acq_rel);
            // Calibration evidence: which bit each button is (only Cross, L3, R3 are known).
            if(pad_logged.fetch_add(1,std::memory_order_relaxed)<200)note("PAD down=%x",down);}
        std::uint32_t x,y;std::memcpy(&x,&data.lx,4);std::memcpy(&y,&data.ly,4);
        stick_x.store(x,std::memory_order_relaxed);stick_y.store(y,std::memory_order_relaxed);}
    hook_diag::stage(hook_diag::pad,6); // capture returned / quiet pad
    if(holding.load(std::memory_order_acquire)){
        // ShellUI has the controller for our panel: its own menus get a quiet pad (Kabuki
        // swallows these events too). We read the presses above.
        PadData quiet{};quiet.skip=data.skip;return quiet;}
    return data;
}
void share_hook(void* event){
    hook_diag::Scope diagnostic(hook_diag::share);
    hook_diag::stage(hook_diag::share,2); // original OnShareButton
    if(ShareCall prior=share_original.load(std::memory_order_acquire))prior(event);
    if(!input_enabled.load(std::memory_order_acquire))return;
    hook_diag::stage(hook_diag::share,3); // original returned / share handling
    note_share(now_ms());
}
bool resolve_update_methods(){
    void* pui=image("/system_ex/common_ex/lib/Sce.PlayStation.PUI.dll");
    void* app=image("/system_ex/common_ex/lib/Sce.Vsh.ShellUI.AppSystem.dll");
    Method* update=method(pui,"Sce.PlayStation.PUI","Application","Update",0);
    find_scene=method(app,"Sce.Vsh.ShellUI.AppSystem","LayerManager","FindContainerSceneByPath",1);
    root_getter=method(pui,"Sce.PlayStation.PUI.UI2","Scene","get_RootWidget",0);
    if(!update||!find_scene||!root_getter||!signature(update,true,0,kind_void)||
       !signature(find_scene,false,1,kind_class)||!signature(root_getter,true,0,kind_class)){
        note("REFUSED required methods/signature missing update=%p find=%p root=%p",update,find_scene,root_getter);return false;}
    if(draws(request.mode)){
        class_application=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI","Application");
        class_scene=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Scene");
        Method* root_scene_getter=class_application?fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_application,"get_RootScene",0):nullptr;
        class_widget=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Widget");
        class_panel=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Panel");
        class_label=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","Label");
        method_text_width=class_label?fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_label,"GetTextWidth",0):nullptr;
        class_font=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","UIFont");
        // Classes are validated before every MethodFromName: a null class is not a
        // safe lookup input in the real runtime, only in our fake.
        if(!class_widget||!class_panel||!class_label||!class_font||!class_application||!class_scene){
            note("REFUSED widget classes missing widget=%p panel=%p label=%p font=%p app=%p scene=%p",
                class_widget,class_panel,class_label,class_font,class_application,class_scene);return false;}
        if(!root_scene_getter||!signature(root_scene_getter,true,0,kind_class)){
            note("REFUSED Application.RootScene signature missing getter=%p",root_scene_getter);return false;}
        method_append=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_widget,"AppendChild",1);
        method_find=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_widget,"FindWidgetByName",1);
        Method* font_ctor=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_font,".ctor",3);
        method_font_ctor=font_ctor;
        class_image=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI.UI2","ImageBox");
        class_asset=fn<void*(*)(void*,const char*,const char*)>(ClassFromName)(pui,"Sce.PlayStation.PUI","ImageAsset");
        method_asset_ctor=class_asset?method_taking(class_asset,".ctor","System.String"):nullptr;
        describe_types();
        resolve_focus_api(pui);
        note("PICTURES image=%p asset=%p ctor=%p",class_image,class_asset,method_asset_ctor);
        Method* remove_scene=fn<Method*(*)(void*,const char*,int)>(MethodFromName)(class_scene,"RemoveFromSuperScene",0);
        if(!method_append||!font_ctor||!remove_scene||
           !signature(method_append,true,1,kind_void)||!signature(font_ctor,true,3,kind_void)||
           !signature(remove_scene,true,0,kind_void)){
            note("REFUSED widget methods/signature missing append=%p find=%p detach=%p font_ctor=%p",
                method_append,method_find,font_ctor);return false;}}
    void* entry=fn<void*(*)(void*)>(CompileMethod)(update);
    note("RESOLVED Update=%p FindContainerSceneByPath=%p RootWidget=%p",entry,find_scene,root_getter);
    if(entry){ // log-only evidence for the hook stage. Never read code bytes:
        // Mono JIT pages here are not data-readable (a memcpy at the entry
        // killed SceShellUI on console, 2026-11-02).
        auto query=fn<ProtectionQuery>(QueryProtection);
        void* lo=nullptr,*hi=nullptr;int prot=0;
        int qrc=query?query(entry,&lo,&hi,&prot):-999;
        note("HOOKDIAG entry=%p qrc=%d prot=%d lo=%p hi=%p",entry,qrc,prot,lo,hi);}
    resolved_update_entry=entry;
    return entry&&now_ms()<request.deadline_ms;
}
void hook_step(const char* text){note("HOOKSTEP %s",text);}
bool prepare_update_hook(void* entry){
    auto query=fn<ProtectionQuery>(QueryProtection);
    note("HOOKSTEP prepare begin");
    if(!prepare_hook(update_hook_store,entry,reinterpret_cast<void*>(&update_hook),query,fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap),hook_step)){
        note("REFUSED Update alignment, permissions or relocatable prologue");return false;}
    auto length=update_hook_store.thunk?std::size_t(14):native_patch_length(update_hook_store.before);
    if(update_hook_store.thunk)note("HOOKSTEP Update already hooked by another payload; chaining to %p",update_hook_store.trampoline);
    note("HOOKSTEP prepared len=%zu bytes=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x tramp=%p",
        (std::size_t)length,
        update_hook_store.before[0],update_hook_store.before[1],update_hook_store.before[2],update_hook_store.before[3],
        update_hook_store.before[4],update_hook_store.before[5],update_hook_store.before[6],update_hook_store.before[7],
        update_hook_store.before[8],update_hook_store.before[9],update_hook_store.before[10],update_hook_store.before[11],
        update_hook_store.before[12],update_hook_store.before[13],update_hook_store.before[14],update_hook_store.before[15],
        update_hook_store.trampoline);
    original.store(reinterpret_cast<Update>(update_hook_store.trampoline),std::memory_order_release);
    note("HOOKSTEP install begin");
    if(!install_hook(update_hook_store,query)){note("REFUSED hook installation/protection restore");return false;}
    note("HOOKSTEP installed");
    return true;
}
bool install_pad_hook(){
    void* core=image("/system_ex/common_ex/lib/Sce.PlayStation.Core.dll");
    Method* get_data=method(core,"Sce.PlayStation.Core.Input","GamePad","GetData",1);
    if(!get_data||!signature(get_data,false,1,kind_valuetype)){
        note("REFUSED GamePad.GetData missing for toggle");return false;}
    void* pad_entry=fn<void*(*)(void*)>(CompileMethod)(get_data);
    if(!pad_entry||now_ms()>=request.deadline_ms)return false;
    auto query=fn<ProtectionQuery>(QueryProtection);
    if(!prepare_hook(pad_hook_store,pad_entry,reinterpret_cast<void*>(&pad_hook),query,
                     fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap))){
        note("REFUSED pad hook preparation");return false;}
    pad_original.store(reinterpret_cast<PadCall>(pad_hook_store.trampoline),std::memory_order_release);
    if(!install_hook(pad_hook_store,query)){note("REFUSED pad hook installation");return false;}
    return true;
}
bool resolve_input_methods(){
    void* core=image("/system_ex/common_ex/lib/Sce.PlayStation.Core.dll");
    void* capture=image("/system_ex/common_ex/lib/Sce.Vsh.ShellUI.CaptureMenu.dll");
    Method* get_data=method(core,"Sce.PlayStation.Core.Input","GamePad","GetData",1);
    Method* on_share=method(capture,"Sce.Vsh.ShellUI.CaptureMenu","EventManager","OnShareButton",1);
    if(!get_data||!on_share||!signature(get_data,false,1,kind_valuetype)||!signature(on_share,false,1,kind_void)){
        note("REFUSED input methods/signature missing get=%p share=%p",get_data,on_share);return false;}
    void* pad_entry=fn<void*(*)(void*)>(CompileMethod)(get_data);
    void* share_entry=fn<void*(*)(void*)>(CompileMethod)(on_share);
    note("RESOLVED GamePad.GetData=%p EventManager.OnShareButton=%p",pad_entry,share_entry);
    if(!pad_entry||!share_entry||now_ms()>=request.deadline_ms)return false;
    auto query=fn<ProtectionQuery>(QueryProtection);
    if(!prepare_hook(pad_hook_store,pad_entry,reinterpret_cast<void*>(&pad_hook),query,fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap),hook_step)||
       !prepare_hook(share_hook_store,share_entry,reinterpret_cast<void*>(&share_hook),query,fn<MprotectCall>(TargetMprotect),fn<MmapCall>(TargetMmap),fn<MunmapCall>(TargetMunmap),hook_step)){
        note("REFUSED input hook preparation");return false;}
    pad_original.store(reinterpret_cast<PadCall>(pad_hook_store.trampoline),std::memory_order_release);
    share_original.store(reinterpret_cast<ShareCall>(share_hook_store.trampoline),std::memory_order_release);
    if(!install_hook(pad_hook_store,query)||!install_hook(share_hook_store,query)){
        note("REFUSED input hook installation");return false;}
    input_enabled.store(true,std::memory_order_release);
    return true;
}
void publish(State state){
    Status s;s.token=request.token;s.at_ms=now_ms();s.state=state;s.updates=updates.load();
    s.scene_attempts=scene_attempts.load();s.game_found=game_found.load();s.root_found=root_found.load();
    s.hook_installed=(update_hook_store.was_installed?1:0)+(pad_hook_store.was_installed?1:0)+(share_hook_store.was_installed?1:0);
    s.hook_removed=(update_hook_store.was_installed&&!update_hook_store.installed?1:0)+
        (pad_hook_store.was_installed&&!pad_hook_store.installed?1:0)+
        (share_hook_store.was_installed&&!share_hook_store.installed?1:0);
    s.widgets_created=widgets_created.load();s.widget_removed=widget_removed.load();
    s.create_attempts=create_attempts.load();s.text_updates=text_updates.load();
    s.pad_polls=pad_polls.load();s.share_events=share_events.load();s.chords=chords.load();
    s.double_presses=double_presses.load();s.last_buttons=last_buttons.load();
    (void)write_file(worker_dir,"status.bin",s);
}
// Lab-only: no Mono, hooks, focus calls or Observing status heartbeat.
State run_audio_probe(){
    using Open=int(*)(int,int,int,unsigned,unsigned,unsigned);
    using Output=int(*)(int,const void*);using Input=int(*)(int,void*);using Close=int(*)(int);
    for(unsigned i=AudioOutInit;i<=AudioOutClose;i++)if(!request.functions[i]){
        note("AUDIOPROBE missing %s",symbols[i]);return State::Refused;}
    const int init=fn<int(*)()>(AudioOutInit)();note("AUDIOPROBE init rc=0x%08x",unsigned(init));
    if(init!=0&&init!=static_cast<int>(0x8026000e))return State::Failed;
    const int out=fn<Open>(AudioOutOpen)(0xff,0,0,256,48000,1);
    note("AUDIOPROBE out open user=0xff type=0 grain=256 rate=48000 param=1 rc=0x%08x",unsigned(out));
    if(out<0)return State::Failed;
    alignas(64) std::int16_t tone[512],samples[256];
    int mic=-1,mic_rc=-1,user=-1,user_rc=-1,last_out=0,last_in=0,peak=0;
    std::uint64_t passes=0,out_errors=0,in_errors=0,count=0,next_open=0;
    const auto began=now_ms();auto last_log=began;double phase=0,squares=0;
    const bool have_mic=request.functions[AudioInOpen]&&request.functions[AudioInInput]&&
        request.functions[AudioInClose]&&request.functions[UserGetForegroundUser];
    if(!have_mic)note("AUDIOPROBE mic functions missing; tone-only, rc=-1 means unavailable/not called");
    auto foreground=[&]{user=-1;user_rc=request.functions[UserGetForegroundUser]?
        fn<int(*)(int*)>(UserGetForegroundUser)(&user):-1;};
    auto report=[&]{
        foreground();int app=-1,app_rc=-1;
        if(request.functions[RunningBigApp])app_rc=fn<int(*)(int*)>(RunningBigApp)(&app);
        const double peak_db=peak?20*std::log10(double(peak)/32768.0):-INFINITY;
        const double rms_db=count&&squares>0?10*std::log10(squares/double(count)/(32768.0*32768.0)):-INFINITY;
        note("AUDIOPROBE elapsed=%.1fs passes=%llu out_fail=%llu out_rc=0x%08x mic=%d mic_open_rc=0x%08x "
             "peak=%.1fdBFS rms=%.1fdBFS samples=%llu in_fail=%llu in_rc=0x%08x user=0x%x user_rc=0x%08x app=0x%x app_rc=0x%08x",
             double(now_ms()-began)/1000,(unsigned long long)passes,(unsigned long long)out_errors,unsigned(last_out),
             mic,unsigned(mic_rc),peak_db,rms_db,(unsigned long long)count,(unsigned long long)in_errors,
             unsigned(last_in),unsigned(user),unsigned(user_rc),unsigned(app),unsigned(app_rc));
        peak=0;squares=0;count=0;last_log=now_ms();};
    char stop[256];path(stop,sizeof stop,worker_dir,"stop-probe");
    note("AUDIOPROBE start 440Hz -20dBFS peak; stop=%s deadline=%llu",stop,(unsigned long long)request.deadline_ms);
    while(now_ms()<request.deadline_ms){
        if(access(stop,F_OK)==0){note("AUDIOPROBE stop-probe found");break;}
        const auto now=now_ms();
        if(mic<0&&now>=next_open){next_open=now+5000;foreground();
            mic_rc=have_mic&&user_rc==0?fn<Open>(AudioInOpen)(user,0,0,256,48000,1):-1;
            note("AUDIOPROBE mic open user=0x%x user_rc=0x%08x type=0 grain=256 rate=48000 param=1 rc=0x%08x",
                unsigned(user),unsigned(user_rc),unsigned(mic_rc));
            if(mic_rc>=0)mic=mic_rc;}
        for(unsigned i=0;i<256;i++){
            const auto sample=std::int16_t(std::sin(phase)*3276.7);tone[2*i]=sample;tone[2*i+1]=sample;
            phase+=2*3.141592653589793*440/48000;if(phase>=2*3.141592653589793)phase-=2*3.141592653589793;}
        // Keep capture and blocking playback in step: exactly one grain each per pass.
        last_out=fn<Output>(AudioOutOutput)(out,tone);++passes;if(last_out<0)++out_errors;
        if(mic>=0){last_in=fn<Input>(AudioInInput)(mic,samples);
            if(last_in<0){++in_errors;note("AUDIOPROBE input rc=0x%08x close rc=0x%08x",unsigned(last_in),
                    unsigned(fn<Close>(AudioInClose)(mic)));mic=-1;next_open=now_ms()+5000;}
            else {for(int sample:samples){int a=sample<0?-sample:sample;if(a>peak)peak=a;squares+=double(sample)*sample;}count+=256;}}
        if(last_out<0)usleep(5333); // failed output must not spin at full CPU
        if(now_ms()-last_log>=1000)report();
    }
    report();
    if(mic>=0)note("AUDIOPROBE mic close rc=0x%08x",unsigned(fn<Close>(AudioInClose)(mic)));
    const int drained=fn<Output>(AudioOutOutput)(out,nullptr);note("AUDIOPROBE drain rc=0x%08x",unsigned(drained));
    const int closed=fn<Close>(AudioOutClose)(out);note("AUDIOPROBE out close rc=0x%08x",unsigned(closed));
    const State result=passes&&!out_errors&&drained>=0&&closed>=0?State::Passed:State::Failed;
    note("AUDIOPROBE final state=%d (output API result; inspect mic metrics and listen for tone)",int(result));return result;
}
#include "relay_worker.inc"
State run(){
    if(request.mode==Mode::AudioProbe)return run_audio_probe();
    domain=fn<void*(*)()>(RootDomain)();if(!domain){note("REFUSED root domain missing");return State::Refused;}
    void* thread=fn<void*(*)(void*)>(ThreadAttach)(domain);if(!thread){note("REFUSED Mono thread attach");return State::Refused;}
    State result=State::Refused;
    do {
        if(request.mode==Mode::Input){
            if(!resolve_input_methods())break;
            note("OBSERVING pad and share for at most60seconds; pure pass-through, no button changes");
        } else {
            void* entry=nullptr;
            if(!resolve_update_methods()||!(entry=resolved_update_entry))break;
            if(request.mode==Mode::Resolve){result=State::Resolved;break;}
            if(!prepare_update_hook(entry))break;
            enabled.store(true,std::memory_order_release);
            if(draws(request.mode)&&install_pad_hook())
                input_enabled.store(true,std::memory_order_release);
            note("OBSERVING Update%s for %s; %s",
                draws(request.mode)?" plus the app's widgets":"",
                request.mode==Mode::Service?"as long as the loader's keepalive is fresh":
                request.mode==Mode::Widget?"at most 60 seconds":"at most 8 seconds",
                draws(request.mode)?"widgets removed on stop or deadline":"no widgets, pad hooks or focus calls");
        }
        if(request.mode==Mode::Service)relay_worker.start();
        auto deadline=now_ms()+(request.mode==Mode::Widget||request.mode==Mode::Input?60000:8000);
        if(deadline>request.deadline_ms)deadline=request.deadline_ms;
        const std::uint64_t began=now_ms();
        for(;;){
            std::uint64_t stop=0;if(read_file(worker_dir,"stop.bin",stop)&&stop==request.token)break;
            if(request.mode==Mode::Service){
                // No fixed end: the loader's heartbeat keeps it. A stale or foreign one
                // (the loader is gone) ends it, after a grace for the first beat.
                Keepalive k;const std::uint64_t now=now_ms();
                const bool fresh=read_file(worker_dir,"keepalive.bin",k)&&k.signature==magic&&
                    k.token==request.token&&k.at_ms<=now+1000&&(k.at_ms>now||now-k.at_ms<keepalive_stale_ms);
                if(!fresh&&now-began>2*keepalive_stale_ms){note("SERVICE keepalive stale; tearing down");break;}
                if(draws(request.mode))(void)ui_stall_watchdog(now);
            } else if(now_ms()>=deadline)break;
            publish(State::Observing);usleep(200000);
        }
        if(request.mode==Mode::Service)relay_worker.finish();
        if(draws(request.mode)){
            teardown.store(true,std::memory_order_release);
            for(unsigned wait=0;wait<100&&widget_removed.load(std::memory_order_acquire)==0;wait++){
                publish(State::Observing);usleep(20000);}
            // CAS so a removal completing on the UI thread in this window is
            // never overwritten by the timeout verdict.
            int stalled=0;
            if(widget_removed.compare_exchange_strong(stalled,-1))
                note("WIDGET teardown timed out; UI thread stalled, cleanup left to ShellUI restart");
            note("WIDGET teardown result=%d",widget_removed.load());
            result=updates.load()>0&&widgets_created.load()==1&&widget_removed.load()==1
                ?State::Passed:State::Failed;
        } else if(request.mode==Mode::Input){
            result=pad_polls.load()>0?State::Passed:State::Failed;
        } else {
            result=updates.load()>0&&root_found.load()?State::Passed:State::Failed;
        }
    }while(false);
    enabled.store(false,std::memory_order_release);
    input_enabled.store(false,std::memory_order_release);
    capture.store(false);release_game("teardown",false); // never leave the game without its controller
    auto query=fn<ProtectionQuery>(QueryProtection);
    // Every installed hook gets its removal attempted; a failed one must not
    // short-circuit the rest.
    bool removed=true;
    if(share_hook_store.installed)removed&=remove_hook(share_hook_store,query);
    if(pad_hook_store.installed)removed&=remove_hook(pad_hook_store,query);
    if(update_hook_store.installed)removed&=remove_hook(update_hook_store,query);
    if(!removed)result=State::RemoveFailed;
    // A pending callback may still use Mono and our trampolines. The module and
    // trampolines stay mapped; widget handles were freed after tree removal.
    fn<void(*)(void*)>(ThreadDetach)(thread);
    note("RESULT state=%d updates=%llu pad_polls=%llu share=%u chords=%u doubles=%u game=%d root=%d widgets=%d removed=%d",
        int(result),(unsigned long long)updates.load(),(unsigned long long)pad_polls.load(),share_events.load(),chords.load(),
        double_presses.load(),game_found.load(),root_found.load(),widgets_created.load(),removed);
    publish(result);
    return result;
}
}
extern "C" __attribute__((visibility("default"))) void* elf_main(void*){
    char p[256];if(!path(p,sizeof p,worker_dir,"worker.lock"))return nullptr;
    int lock=open(p,O_CREAT|O_RDWR,0600);if(lock<0)return nullptr;
    if(flock(lock,LOCK_EX|LOCK_NB)){
        Request pending;if(read_file(worker_dir,"request.bin",pending)&&pending.mode==Mode::AudioProbe)
            note("AUDIOPROBE refused: worker.lock busy; turn visual overlay off");
        close(lock);return nullptr;}
    if(!read_file(worker_dir,"request.bin",request)||!valid(request,getpid(),OVERLAY_BUILD,request.epoch,now_ms())){
        close(lock);return nullptr;}
    note("START build=%016llx mode=%u",(unsigned long long)request.build,unsigned(request.mode));
    olog("START build=%016llx mode=%u protocol=%u",(unsigned long long)request.build,unsigned(request.mode),request.protocol);
    State result=run();
    olog("STOP state=%d updates=%llu pad_polls=%llu mute_chords=%u",int(result),(unsigned long long)updates.load(),
        (unsigned long long)pad_polls.load(),mute_chords.load());
    publish(result);close(lock);return nullptr;
}
