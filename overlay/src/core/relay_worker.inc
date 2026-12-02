// SPDX-License-Identifier: GPL-3.0-or-later
// Included inside the worker namespace. No Mono, no strong socket/pthread imports.
struct RelayWorker {
    std::atomic<bool> stop{false},done{false};
    pthread_t thread{};
    bool started=false;
    int fd=-1,out=-1,in=-1;
    unsigned wanted=0;
    bool personal=false,out_personal=false; // C frame bit 2 asks for PERSONAL; out_personal is the open port
    bool padspk=false; // C frame bits 2+3 ask for PADSPK, the controller's own speaker (src/audio_route.h)
    int out_port=0,opened_for=0; // the open port type, and the port that was asked for when it opened
    static constexpr int PortMain=0,PortPersonal=3,PortPadSpk=4; // sceAudioOutOpen type (shadPS4 OrbisAudioOutPort)
    static constexpr unsigned S16Mono=0,S16Stereo=1; // sceAudioOutOpen format (shadPS4 OrbisAudioOutParamFormat)
    bool mono=false; // the open port takes mono grains (PADSPK)
    bool first_output=false; // the next output call is the port's first: its rc is logged
    int want_port()const{return padspk?PortPadSpk:personal?PortPersonal:PortMain;}
    static const char* port_name(int port){return port==PortPadSpk?"PADSPK":port==PortPersonal?"PERSONAL":"MAIN";}
    bool unavailable=false;
    voice_relay_parser parser{};
    RelayAudio audio;
    std::uint8_t tx[8192]{};
    unsigned tx_len=0;
    std::uint64_t grains=0,underruns=0,primes=0,mic_grains=0,mic_errors=0,last_log=0;
    using Open=int(*)(int,int,int,unsigned,unsigned,unsigned);
    using Close=int(*)(int);
    using Output=int(*)(int,const void*);
    using Input=int(*)(int,void*);
    using Send=ssize_t(*)(int,const void*,size_t,int);
    using Recv=ssize_t(*)(int,void*,size_t,int);
    using Poll=int(*)(pollfd*,nfds_t,int);
    int error()const{return *fn<int*(*)()>(RelayError)();}
    bool flush(){
        while(tx_len){
            const auto n=fn<Send>(RelaySend)(fd,tx,tx_len,MSG_DONTWAIT);
            if(n<0&&error()==EINTR)continue;
            if(n<0&&(error()==EAGAIN||error()==EWOULDBLOCK))return true;
            if(n<=0)return false;
            std::memmove(tx,tx+n,tx_len-unsigned(n));tx_len-=unsigned(n);
        }
        return true;
    }
    bool send_frame(unsigned char type,unsigned flags,const void* bytes,unsigned n){
        if(tx_len+4+n>sizeof tx)return false;
        voice_relay_header(tx+tx_len,type,std::uint8_t(flags),n);
        if(n)std::memcpy(tx+tx_len+4,bytes,n);
        tx_len+=4+n;return flush();
    }
    unsigned status()const{return (out>=0?1:0)|(in>=0?2:0)|(unavailable?4:0);}
    bool report(){return send_frame('S',status(),nullptr,0);}
    void close_audio(){
        if(in>=0){note("RELAY AudioIn close rc=0x%x",unsigned(fn<Close>(AudioInClose)(in)));in=-1;if(fd>=0)(void)report();}
        if(out>=0){note("RELAY AudioOut close rc=0x%x",unsigned(fn<Close>(AudioOutClose)(out)));out=-1;if(fd>=0)(void)report();}
        audio.clear();
    }
    bool update_audio(){
        // Reopen only when the asked-for port changed: a port that fell back stays open.
        if(out>=0&&opened_for!=want_port()&&(wanted&1)){note("RELAY AudioOut close rc=0x%x",unsigned(fn<Close>(AudioOutClose)(out)));out=-1;audio.clear();}
        if(!(wanted&1)&&out>=0){note("RELAY AudioOut close rc=0x%x",unsigned(fn<Close>(AudioOutClose)(out)));out=-1;audio.clear();if(!report())return false;}
        if(!(wanted&2)&&in>=0){note("RELAY AudioIn close rc=0x%x",unsigned(fn<Close>(AudioInClose)(in)));in=-1;if(!report())return false;}
        if((wanted&1)&&out<0){
            int rc=fn<int(*)()>(AudioOutInit)();note("RELAY AudioOut init rc=0x%x",unsigned(rc));
            // Call output (audio_out_device, src/audio_route.h): PERSONAL (controller headphone jack /
            // speaker) or PADSPK (controller speaker) are opt-in. The SDK headers
            // define no port enum; values are sceAudioOutOpen's type argument (shadPS4 OrbisAudioOutPort).
            // A failed open falls back PADSPK -> PERSONAL -> MAIN and keeps the call alive.
            const int want=want_port();
            out=-1;out_personal=false;out_port=PortMain;opened_for=want;mono=false;first_output=true;
            if(want!=PortMain){
                int user=-1;int urc=fn<int(*)(int*)>(UserGetForegroundUser)(&user);
                if(want==PortPadSpk){
                    // The controller has one speaker: the port is mono. Asked for stereo it answers
                    // 0x80260007, SCE_AUDIO_OUT_ERROR_INVALID_FORMAT (console log, ovl19), so mono
                    // goes first; stereo stays as a second try in case a firmware wants it.
                    const unsigned formats[]={S16Mono,S16Stereo};
                    for(unsigned format:formats){
                        out=urc==0?fn<Open>(AudioOutOpen)(user,PortPadSpk,0,256,48000,format):-1;
                        note("RELAY AudioOut open PADSPK user=0x%x user_rc=0x%x format=%s rc=0x%x",unsigned(user),unsigned(urc),format==S16Mono?"S16_MONO":"S16_STEREO",unsigned(out));
                        if(out>=0){out_port=PortPadSpk;mono=format==S16Mono;break;}
                        if(urc!=0)break;
                    }
                    if(out<0)note("RELAY AudioOut open PADSPK failed user=0x%x user_rc=0x%x rc=0x%x, trying PERSONAL",unsigned(user),unsigned(urc),unsigned(out));
                }
                if(out<0){
                    out=urc==0?fn<Open>(AudioOutOpen)(user,PortPersonal,0,256,48000,1):-1;
                    if(out>=0)out_port=PortPersonal;
                    else note("RELAY AudioOut open PERSONAL failed user=0x%x user_rc=0x%x rc=0x%x, using MAIN",unsigned(user),unsigned(urc),unsigned(out));
                }
                out_personal=out>=0;
            }
            if(out<0)out=fn<Open>(AudioOutOpen)(0xff,PortMain,0,256,48000,1);
            note("relay: output port=%s (type=%d, rate=48000, asked=%s)",port_name(out_port),out_port,port_name(want));
            note("RELAY AudioOut open rc=0x%x",unsigned(out));
            if(!report()||out<0)return false;
        }
        if((wanted&2)&&in<0&&!unavailable){
            int user=-1;int rc=fn<int(*)(int*)>(UserGetForegroundUser)(&user);
            in=rc==0?fn<Open>(AudioInOpen)(user,0,0,256,48000,1):-1;
            note("RELAY AudioIn open user=0x%x user_rc=0x%x rc=0x%x",unsigned(user),unsigned(rc),unsigned(in));
            if(in<0)unavailable=true;
            if(!report())return false;
        }
        return true;
    }
    static int frame(void* context,std::uint8_t type,std::uint8_t flags,const std::uint8_t* data,unsigned n){
        auto& r=*static_cast<RelayWorker*>(context);
        if(type=='C'){
            if(n)return 0;
            r.wanted=flags&3;r.personal=(flags&4)!=0;r.padspk=(flags&12)==12;
            note("RELAY C play=%u mic=%u personal=%u padspk=%u",flags&1,(flags>>1)&1,(flags>>2)&1,unsigned(r.padspk));
            if(!(r.wanted&1))r.audio.clear();
        }else if(type=='P'){
            if(n&3)return 0;
            if(r.wanted&1)r.audio.push(data,n);
        }
        return 1;
    }
    bool read_frames(){
        std::uint8_t bytes[4096];
        for(unsigned budget=0;budget<16;budget++){
            const auto n=fn<Recv>(RelayRecv)(fd,bytes,sizeof bytes,MSG_DONTWAIT);
            if(n>0){if(!voice_relay_feed(&parser,bytes,size_t(n),frame,this))return false;}
            else if(n<0&&error()==EINTR)continue;
            else return n<0&&(error()==EAGAIN||error()==EWOULDBLOCK);
        }
        return true;
    }
    bool connect_core(){
        char key[64];FILE* f=std::fopen("/user/data/homebrew/PPSA99072/control.key","rb");
        if(!f)return false;
        bool ok=std::fread(key,1,sizeof key,f)==sizeof key;std::fclose(f);if(!ok)return false;
        fd=fn<int(*)(int,int,int)>(RelaySocket)(AF_INET,SOCK_STREAM,0);if(fd<0)return false;
        const int one=1;
        auto option=fn<int(*)(int,int,int,const void*,socklen_t)>(RelaySetSockOpt);
#ifdef SO_NOSIGPIPE
        if(option(fd,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof one))return false;
#endif
        if(option(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof one))return false;
        sockaddr_in address{};address.sin_family=AF_INET;
        // Network order constants, avoiding new htons/htonl imports in the blob.
        auto* port=reinterpret_cast<unsigned char*>(&address.sin_port);port[0]=9046>>8;port[1]=9046&255;
        auto* ip=reinterpret_cast<unsigned char*>(&address.sin_addr);ip[0]=127;ip[3]=1;
        if(fn<int(*)(int,const sockaddr*,socklen_t)>(RelayConnect)(fd,reinterpret_cast<sockaddr*>(&address),sizeof address))return false;
        std::memcpy(tx,key,sizeof key);tx_len=sizeof key;
        char ack[2]{};unsigned have=0;const auto deadline=now_ms()+2000;
        while(!stop.load()&&now_ms()<deadline&&(have<2||tx_len)){
            if(!flush())return false;
            auto n=fn<Recv>(RelayRecv)(fd,ack+have,2-have,MSG_DONTWAIT);
            if(n>0)have+=unsigned(n);
            else if(!n)return false;
            else if(error()!=EAGAIN&&error()!=EWOULDBLOCK&&error()!=EINTR)return false;
            if(have<2){pollfd p{fd,short(POLLIN|(tx_len?POLLOUT:0)),0};fn<Poll>(RelayPoll)(&p,1,20);}
        }
        if(have!=2||ack[0]!='O'||ack[1]!='K'||stop.load())return false;
        note("RELAY connected");return report();
    }
    void run(){
        note("RELAY thread start");last_log=now_ms();
        while(!stop.load()){
            if(fd<0){
                if(!connect_core()){
                    if(fd>=0)close(fd);fd=-1;tx_len=0;
                    for(unsigned i=0;i<50&&!stop.load();i++)usleep(20000);
                    continue;
                }
            }
            bool ok=read_frames()&&update_audio()&&flush();
            if(ok){
                // Exactly one playback and one capture grain per pass.
                std::int16_t playback[512],mic[256];
                if(out>=0){const bool primed=audio.primed;
                    if(!audio.render(playback))++underruns;
                    if(!primed&&audio.primed)++primes;
                    if(mono)relay_to_mono(playback,256);
                    int rc=fn<Output>(AudioOutOutput)(out,playback);++grains;
                    if(first_output){first_output=false;note("RELAY AudioOut first output port=%s %s rc=0x%x",port_name(out_port),mono?"mono":"stereo",unsigned(rc));}
                    if(rc<0){note("RELAY AudioOut output rc=0x%x",unsigned(rc));ok=false;}}
                if(in>=0){int rc=fn<Input>(AudioInInput)(in,mic);
                    if(rc<0){++mic_errors;unavailable=true;note("RELAY AudioIn read rc=0x%x",unsigned(rc));
                        note("RELAY AudioIn close rc=0x%x",unsigned(fn<Close>(AudioInClose)(in)));in=-1;ok=report()&&ok;}
                    else{++mic_grains;ok=send_frame('M',0,mic,sizeof mic)&&ok;}}
                if(out<0&&in<0){pollfd p{fd,short(POLLIN|(tx_len?POLLOUT:0)),0};if(fn<Poll>(RelayPoll)(&p,1,20)<0&&error()!=EINTR)ok=false;}
            }
            if(now_ms()-last_log>=5000){
                note("RELAY grains=%llu underruns=%llu primes=%llu queue=%u ratio_q16=%u mic=%llu errors=%llu",
                    (unsigned long long)grains,(unsigned long long)underruns,(unsigned long long)primes,audio.count,audio.ratio(),
                    (unsigned long long)mic_grains,(unsigned long long)mic_errors);
                hook_diag::report(note); // relay thread only; hooks never log diagnostics
                grains=underruns=primes=mic_grains=mic_errors=0;last_log=now_ms();
            }
            if(!ok){close_audio();close(fd);fd=-1;wanted=0;personal=false;padspk=false;unavailable=false;tx_len=0;parser={};note("RELAY disconnected");
                for(unsigned i=0;i<50&&!stop.load();i++)usleep(20000);}
        }
        close_audio();if(fd>=0)close(fd);fd=-1;done.store(true,std::memory_order_release);
    }
    static void* entry(void* context){static_cast<RelayWorker*>(context)->run();return nullptr;}
    void start(){
        for(unsigned i=AudioOutInit;i<=RelayError;i++)if(!request.functions[i]){ // not the focus reads after it
            note("RELAY thread skipped missing %s",symbols[i]);return;}
        int rc=fn<int(*)(pthread_t*,const pthread_attr_t*,void*(*)(void*),void*)>(RelayThreadCreate)(&thread,nullptr,entry,this);
        started=rc==0;note("RELAY thread create rc=%d",rc);
    }
    void finish(){
        if(!started)return;
        stop.store(true);
        for(unsigned i=0;i<100&&!done.load(std::memory_order_acquire);i++)usleep(20000);
        if(done.load(std::memory_order_acquire))note("RELAY thread join rc=%d",fn<int(*)(pthread_t,void**)>(RelayThreadJoin)(thread,nullptr));
        else note("RELAY thread stop timed out; static context retained until ShellUI restart");
    }
};
static RelayWorker relay_worker;
