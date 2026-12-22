#include "../Source/DSP/DrumReplacerCore.h"
#include <iostream>
#include <limits>
#include <stdexcept>
#include <cstdlib>
#include <new>

static bool allocationProbe=false;
static size_t allocationCount=0,deallocationCount=0;
void* operator new(std::size_t n){if(allocationProbe)++allocationCount;if(void* p=std::malloc(n?n:1))return p;throw std::bad_alloc();}
void* operator new[](std::size_t n){return ::operator new(n);}
void operator delete(void* p) noexcept {if(p&&allocationProbe)++deallocationCount;std::free(p);}
void operator delete[](void* p) noexcept {::operator delete(p);}
void operator delete(void* p,std::size_t) noexcept {::operator delete(p);}
void operator delete[](void* p,std::size_t) noexcept {::operator delete(p);}

void require(bool x,const char* message){if(!x)throw std::runtime_error(message);}
using hem::drum::Core;using hem::drum::Bank;using hem::drum::Parameters;
int main(){try{
    for(double rate:{8000.,44100.,48000.,96000.,192000.}) {
        Core core;require(core.prepare(rate,{}),"Empty bank must prepare");
        const int latency=int(std::ceil(rate*.003));require(core.latencySamples()==latency,"Latency contract");
        std::vector<float> l(size_t(latency+64),0),r(l);l[0]=.5f;r[0]=-.25f;
        core.process(l.data(),r.data(),int(l.size()),{});
        for(size_t i=0;i<l.size();++i){require(l[i]==(i==size_t(latency)?.5f:0),"Missing bank dry left");require(r[i]==(i==size_t(latency)?-.25f:0),"Missing bank dry right");}
    }
    const double rate=48000;std::array<float,32> sample{},sampleR{};sample[0]=1;sampleR[0]=-.5f;
    Bank bank{};bank[0]={sample.data(),sampleR.data(),32,rate};Parameters params;params.velocityMatch=0;
    Core core;require(core.prepare(rate,bank),"Sample prepare");
    std::vector<float> l(4096),r(4096);l[0]=.25f;core.process(l.data(),r.data(),int(l.size()),params);
    require(l[144]==1 && r[144]==-.5f,"Wet onset aligns to 3ms; preserve sample stereo");
    require(core.telemetryOnAudioThread().acceptedHits==1,"One linked hit");
    require(core.telemetryOnAudioThread().startedLayers==1,"One layer");
    for(size_t i=0;i<l.size();++i)if(i!=144)require(l[i]==0&&r[i]==0,"Unexpected wet sample");
    // Four simultaneous layers; soloing a missing layer cannot suppress valid audio.
    bank[1]={sample.data(),nullptr,32,rate};require(core.prepare(rate,bank),"Two layers");
    params.solo[3]=true;std::fill(l.begin(),l.end(),0);std::fill(r.begin(),r.end(),0);r[0]=1;
    core.process(l.data(),r.data(),int(l.size()),params);require(l[144]==2&&r[144]==.5f,"Missing solo handling and mono duplication");
    params.solo[1]=true;require(core.prepare(rate,bank),"Reprepare");std::fill(l.begin(),l.end(),0);std::fill(r.begin(),r.end(),0);l[0]=1;
    core.process(l.data(),r.data(),int(l.size()),params);require(l[144]==1&&r[144]==1,"Solo valid layer only");
    // Refractory duration and scheduling must be independent of block boundaries.
    params={};params.retriggerMs=1;params.velocityMatch=1;bank[1]={};
    std::vector<float> input(4096),inputR(4096);for(int i=0;i<3800;i+=48){input[size_t(i)]=.25f;inputR[size_t(i)]=-.5f;}
    auto reference=input,referenceR=inputR;require(core.prepare(rate,bank),"Reference prepare");core.process(reference.data(),referenceR.data(),4096,params);
    require(reference[144]==.5f && referenceR[144]==-.25f,"Velocity uses linked onset peak");
    require(core.telemetryOnAudioThread().acceptedHits==80,"Exact retrigger boundary accepts every hit");
    for(int block:{1,17,64,128,257,1024}) {
        Core split;require(split.prepare(rate,bank),"Split prepare");auto a=input,b=inputR;
        for(int pos=0;pos<4096;pos+=block)split.process(a.data()+pos,b.data()+pos,std::min(block,4096-pos),params);
        require(a==reference&&b==referenceR,"Block partition changed scheduling/audio");
        require(split.telemetryOnAudioThread().acceptedHits==80,"Block partition changed hit count");
    }
    // Sustained maximum retrigger density, four long layers, deterministic
    // voice stealing: no callback allocation OR deallocation is permitted.
    std::vector<float> longSample(48000,.125f);Bank dense{};
    for(auto& slot:dense)slot={longSample.data(),nullptr,int(longSample.size()),rate};
    Core stressed,stressedAgain;require(stressed.prepare(rate,dense)&&stressedAgain.prepare(rate,dense),"Dense prepare");
    std::vector<float> stressL(48000),stressR(48000);
    for(int i=0;i<48000;i+=48)stressL[size_t(i)]=1;
    auto repeatL=stressL,repeatR=stressR;
    allocationProbe=true;
    stressed.process(stressL.data(),stressR.data(),48000,params);
    allocationProbe=false;
    require(allocationCount==0&&deallocationCount==0,"Callback heap allocation/deallocation");
    stressedAgain.process(repeatL.data(),repeatR.data(),48000,params);
    require(stressL==repeatL&&stressR==repeatR,"Voice stealing is nondeterministic");
    const auto stress=stressed.telemetryOnAudioThread();
    require(stress.acceptedHits==1000&&stress.stolenVoices>0,"Dense detector/stealing not exercised");
    require(stress.soundingVoices<=32&&stress.fadingVoices<=32,"Voice/tail bound");
    for(int i=0;i<48000;++i)require(std::isfinite(stressL[size_t(i)])&&std::isfinite(stressR[size_t(i)]),"Dense nonfinite output");
    bank[0].sampleRate=44100;require(!core.setBankStopped(bank),"Reject wrong prepared rate");bank[0].sampleRate=rate;
    sample[1]=std::numeric_limits<float>::quiet_NaN();require(!core.setBankStopped(bank),"Reject nonfinite resource");sample[1]=0;
    require(!core.prepare(std::numeric_limits<double>::infinity(),bank),"Reject infinite sample rate");
    require(core.setBankStopped({}),"Clear bank stopped");l.assign(512,0);r.assign(512,0);l[0]=std::numeric_limits<float>::infinity();r[0]=std::numeric_limits<float>::quiet_NaN();core.process(l.data(),r.data(),512,params);
    for(int i=0;i<512;++i)require(std::isfinite(l[size_t(i)])&&std::isfinite(r[size_t(i)]),"Nonfinite input escaped");
    // One hit counts once at every Sensitivity that can hear it (the 2026-12 audit counted 2 to 4).
    {
        std::vector<float> tick(480);for(size_t i=0;i<tick.size();++i)tick[i]=float(std::sin(double(i)*.05)*std::exp(-double(i)*.01));
        for(double fs:{44100.,48000.,96000.})for(int kind=0;kind<5;++kind)for(double gap:{.5,.125})for(float sensitivity:{.25f,.5f,.75f,1.f}) {
            Bank one{};one[0]={tick.data(),nullptr,int(tick.size()),fs};Core counter;require(counter.prepare(fs,one),"Counting prepare");
            std::vector<float> left(size_t(fs*4.2)),right;int hits=0;uint32_t random=12345;
            for(double at=.1;at<4;at+=gap,++hits)for(size_t i=0;i<size_t(fs*.45)&&size_t(at*fs)+i<left.size();++i) {
                const double t=double(i)/fs,w=6.283185307179586*t;random=random*1664525u+1013904223u;const double noise=double(random)/2147483648.-1;
                const double drum=kind==0?std::sin(55*w)*std::exp(-t*25):kind==1?std::sin(80*w)*std::exp(-t*40)
                    :kind==2?.5*std::sin(190*w)*std::exp(-t*30)+.6*noise*std::exp(-t*25):kind==3?std::sin(45*w)*std::exp(-t*5)
                    :(.6*std::sin(110*w)+.4*std::sin(171*w))*std::exp(-t*9);
                const double end=t<.4?1:.5+.5*std::cos(62.83185307179586*(t-.4)); // a drum cut off dead is a click, and a click is a hit
                left[size_t(at*fs)+i]+=float(.7*end*drum);
            }
            right=left;Parameters setting;setting.sensitivity=sensitivity;
            counter.process(left.data(),right.data(),int(left.size()),setting);
            require(counter.telemetryOnAudioThread().acceptedHits==uint64_t(hits),"One drum hit must count once");
        }
    }
    // Fast rolls on drums that still ring, down to -30 dB, and hi-hats leaking in between: every hit once, nothing else.
    // Before 0.12.4 the tom counted 31 extra at 125 ms and missed 22 of 32 at 83 ms, the 808 missed 13 at 63 ms.
    {
        std::vector<float> tick(64,.5f);int wrong=0,cases=0;std::uint32_t random=99;
        const auto noise=[&]{random=random*1664525u+1013904223u;return double(random)/2147483648.-1;};
        for(double fs:{44100.,48000.,96000.})for(int kind=0;kind<4;++kind)for(double gap:{.5,.25,.125,.083,.063})for(int quiet=0;quiet<2;++quiet)for(int hats=0;hats<2;++hats) {
            constexpr int count=32;Bank one{};one[0]={tick.data(),nullptr,int(tick.size()),fs};Core counter;require(counter.prepare(fs,one),"Roll prepare");
            std::vector<float> left(size_t((count*gap+.5)*fs)),right;const double level=quiet?.0316:.8,pi2=6.283185307179586;
            for(int hit=0;hit<count;++hit)for(size_t i=0,at=size_t((.1+hit*gap)*fs);i<size_t(fs*.9)&&at+i<left.size();++i) {
                const double t=double(i)/fs,end=t<.6?1:.5+.5*std::cos(.5*pi2*(t-.6)/.3);
                const auto glide=[&](double from,double to,double speed){return pi2*(to*t+(from-to)*(1-std::exp(-t*speed))/speed);};
                const double drum=kind==0?(std::sin(glide(130,90,12))+.4*std::sin(glide(205,143,12)))/1.3*std::exp(-t*6)*std::min(1.,t/.002) // low tom
                    :kind==1?(std::sin(pi2*110*t)+.8*std::sin(pi2*121*t)+.4*std::sin(pi2*175*t))/2*std::exp(-t*5)*std::min(1.,t/.003) // two heads beating
                    :kind==2?std::sin(glide(110,45,25))*std::exp(-t*2.5)*std::min(1.,t/.002) // long 808
                    :std::sin(glide(160,50,30))*std::exp(-t*9)*std::min(1.,t/.001);
                left[at+i]+=float(level*end*drum);
            }
            if(hats)for(int hit=0;hit<count;++hit) {
                std::array<double,3> low{};const double k=1-std::exp(-pi2*5000/fs);
                for(size_t i=0,at=size_t((.1+(hit+.5)*gap)*fs);i<size_t(fs*.05)&&at+i<left.size();++i) {
                    double x=noise();for(auto& v:low){v+=k*(x-v);x-=v;}left[at+i]+=float(level*.05*1.6*x*std::exp(-60*double(i)/fs));
                }
            }
            right=left;Parameters setting;setting.sensitivity=quiet?.7f:.5f;
            counter.process(left.data(),right.data(),int(left.size()),setting);
            const auto found=counter.telemetryOnAudioThread().acceptedHits;++cases;
            if(found!=uint64_t(count)){++wrong;std::cerr<<"roll kind "<<kind<<" gap "<<gap<<" quiet "<<quiet<<" hats "<<hats<<" rate "<<fs<<": "<<found<<" of "<<count<<"\n";}
        }
        std::cout<<"rolls: "<<cases-wrong<<" of "<<cases<<" exact\n";
        require(wrong==0,"A drum roll must count every hit once");
    }
    std::cout<<"PASS Drum core: dry/wet latency, stereo layers, missing/valid solo, linked velocity, retrigger boundaries, block partition, resource/input rejection\n";return 0;
}catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}}
