#pragma once
// Original, dependency-free bounded-lookahead waveform estimation. This cannot
// recover the original samples erased by clipping. See RestorationModules docs.
#include "DspCore.h"
#include <cstdint>
#include <limits>

namespace hem {
struct ClipRepairSettings {
    float threshold=-0.3f;          // dBFS, [-24, 0]
    float interpolationLength=2;   // maximum plateau length, ms, [0.1, 4]
    float amount=0;                // percent, [0, 100]; neutral by default
    float output=0;                // dB, [-24, 6]
    int algorithm=1;               // 0: cubic Hermite; 1: local sinusoidal model, and where the sound is
                                   // more than one tone, prediction from the clean sound on both sides
    bool listenRepair=false;
    bool bypass=false;
};

class ClipRepairCore {
public:
    using Settings=ClipRepairSettings;
    using Pair=std::array<float,2>;
    void prepare(double sampleRate,const Settings& initial={}) {
        validRate_=std::isfinite(sampleRate)&&sampleRate>=8000&&sampleRate<=384000;
        rate_=validRate_?sampleRate:48000.0;
        // floor, not ceil: the reported delay never exceeds six milliseconds.
        delay_=static_cast<int>(std::floor(rate_*0.006));
        context_=std::max(3,static_cast<int>(std::floor(rate_*0.00075)));
        step_=std::max(1,static_cast<int>(std::lround(rate_/48000)));
        ahead_=std::max(2,delay_/step_-1);
        behind_=std::max(ahead_,3*ahead_);
        workPerSample_=workPerSecond/rate_;workReserve_=workPerSecond*0.003;
        ringSize_=static_cast<std::size_t>(delay_+std::max(delay_,(behind_+1)*step_)+16);
        dry_.assign(ringSize_,{});
        estimate_.assign(ringSize_,{});
        const auto window=static_cast<std::size_t>(behind_+ahead_+maximumUnknown+2);
        for(auto* v:{&sound_,&forward_,&backward_}) v->assign(window,0);
        clipped_.assign(window,0);
        unknown_.assign(maximumUnknown,0);answer_.assign(maximumUnknown,0);
        matrix_.assign(maximumUnknown*maximumUnknown,0);
        patch_.assign(static_cast<std::size_t>(maximumUnknown*step_),0);
        settings_=sanitise(initial);
        reset();
    }
    // Preserve the latest settings, reset history/counters and finish all ramps.
    void reset() noexcept {
        std::fill(dry_.begin(),dry_.end(),Pair{});
        std::fill(estimate_.begin(),estimate_.end(),Pair{});
        position_=0;modelAge_={-1,-1};work_=workReserve_;suppress_={};suppressLevel_={};skipUntil_={};level_={};practice_={};nextPractice_={};deep_={};left_={1,1};
        clips_=repairs_=skips_=0;
        amount_.reset(rate_,settings_.amount*0.01f);
        output_.reset(rate_,gain(settings_.output));
        enabled_.reset(rate_,settings_.bypass?0.f:1.f);
        listen_.reset(rate_,settings_.listenRepair?1.f:0.f);
        publish(0,0,0);
    }
    int latency() const noexcept { return delay_; }
    double sampleRate() const noexcept { return rate_; }
    bool preparedRateWasValid() const noexcept { return validRate_; }
    void process(float* left,float* right,int n,const Settings& settings) noexcept {
        processObserved(left,right,n,settings,[](const Pair&,const Pair&,const Pair&,float) noexcept {});
    }
    // The observer is synchronous and must itself be realtime-safe/noexcept.
    // dry: delayed original; wet: normal listening output, including gain/bypass;
    // delta: ONLY the applied waveform repair, after gain/bypass, excluding gain
    // changes to the original. Listen Repair emits delta, with a 10 ms crossfade.
    // activity is 1 exactly when either channel has an applied repair this frame.
    template<class Observer>
    void processObserved(float* left,float* right,int n,const Settings& settings,
                         Observer&& observer) noexcept {
        if(n<=0||left==nullptr||right==nullptr||dry_.empty()) return;
        settings_=sanitise(settings);
        amount_.set(settings_.amount*0.01f);
        output_.set(gain(settings_.output));
        enabled_.set(settings_.bypass?0.f:1.f);
        listen_.set(settings_.listenRepair?1.f:0.f);
        const double threshold=static_cast<double>(gain(settings_.threshold));
        const int maximum=std::max(1,static_cast<int>(std::floor(rate_*settings_.interpolationLength*0.001)));
        float blockPeak=0,blockRepair=0,blockActivity=0;
        for(int i=0;i<n;++i,++position_) {
            const auto inputSlot=slot(position_);
            dry_[inputSlot]={finiteInput(left[i]),finiteInput(right[i])};
            estimate_[inputSlot]=dry_[inputSlot];
            work_=std::min(workReserve_,work_+workPerSample_);
            const auto when=position_-delay_;
            Pair dry{},wet{},delta{};
            if(when>=0) {
                for(std::size_t channel=0;channel<2;++channel) {
                    if(settings_.algorithm==1) practise(when,channel,threshold,maximum);
                    inspect(when,channel,threshold,maximum,settings_.algorithm);
                }
                dry=dry_[slot(when)];
            }
            const double amount=amount_.next(),out=output_.next(),enabled=enabled_.next();
            const double audition=listen_.next();
            float frameActivity=0;
            for(std::size_t channel=0;channel<2;++channel) {
                const double original=dry[channel];
                const double estimate=when>=0?estimate_[slot(when)][channel]:0;
                const double change=amount*(estimate-original);
                // Explicit identity branches preserve signed zeros and all
                // finite dry samples bit-for-bit in neutral and bypass modes.
                if(enabled==0||(out==1&&change==0)) wet[channel]=dry[channel];
                else wet[channel]=boundedFloat(original+enabled*(out*(original+change)-original));
                const float noRepair=(enabled==0||out==1)?dry[channel]:
                    boundedFloat(original+enabled*(out*original-original));
                delta[channel]=boundedFloat(static_cast<double>(wet[channel])-noRepair);
                const float audible=(audition==0||enabled==0)?wet[channel]:
                    boundedFloat(static_cast<double>(wet[channel])+audition*
                        (static_cast<double>(delta[channel])-wet[channel])*enabled);
                if(channel==0) left[i]=audible; else right[i]=audible;
                // Count applied corrections only: detection, output gain,
                // amount=0, fully bypassed events do not count as repairs.
                if(delta[channel]!=0) { ++repairs_;frameActivity=1; }
                blockPeak=std::max(blockPeak,std::abs(audible));
                blockRepair=std::max(blockRepair,std::abs(delta[channel]));
            }
            blockActivity=std::max(blockActivity,frameActivity);
            observer(dry,wet,delta,frameActivity);
        }
        publish(blockPeak,blockRepair,blockActivity);
    }
    // Cumulative per-channel plateau events / delivered repaired samples.
    // Publish once per process call; independent relaxed atomic snapshots.
    std::atomic<std::uint64_t> clipEvents{0},repairedSamples{0},skippedEvents{0};
    std::atomic<float> peak{0},repairPeak{0},activity{0};

private:
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "ClipRepair requires lock-free 64-bit telemetry atomics");
    static_assert(std::atomic<float>::is_always_lock_free,
                  "ClipRepair requires lock-free float telemetry atomics");
    static float finiteInput(float x) noexcept { return std::isfinite(x)?x:0.f; }
    static float boundedFloat(double x) noexcept {
        const double limit=std::numeric_limits<float>::max();
        return static_cast<float>(std::clamp(x,-limit,limit));
    }
    static float checked(float x,float fallback,float lo,float hi) noexcept {
        return std::isfinite(x)?std::clamp(x,lo,hi):fallback;
    }
    static Settings sanitise(Settings s) noexcept {
        s.threshold=checked(s.threshold,-0.3f,-24,0);
        s.interpolationLength=checked(s.interpolationLength,2,0.1f,4);
        s.amount=checked(s.amount,0,0,100);
        s.output=checked(s.output,0,-24,6);
        s.algorithm=s.algorithm==0?0:1;
        return s;
    }
    std::size_t slot(std::int64_t t) const noexcept { return static_cast<std::size_t>(t)%ringSize_; }
    double sample(std::int64_t t,std::size_t c) const noexcept {
        return t<0?0:static_cast<double>(dry_[slot(t)][c]);
    }
    static double tolerance(double level) noexcept { return std::max(2.e-7,std::abs(level)*2.e-6); }
    static bool flat(double x,double level) noexcept {
        return x*level>0&&std::abs(x-level)<=tolerance(level);
    }
    void inspect(std::int64_t start,std::size_t c,double threshold,int maximum,int algorithm) noexcept {
        const double level=sample(start,c);
        if(suppress_[c]) {
            if(flat(level,suppressLevel_[c])) return;
            suppress_[c]=false;
        }
        if(start<skipUntil_[c]||std::abs(level)<threshold) return;
        // Three samples plus an actual start: an isolated high sample/rounded
        // peak is never enough to infer clipping.
        if(flat(sample(start-1,c),level)||!flat(sample(start+1,c),level)||
           !flat(sample(start+2,c),level)) return;
        ++clips_;level_[c]=std::abs(level);
        int length=3;
        while(length<=maximum&&flat(sample(start+length,c),level)) ++length;
        if(length>maximum) {
            ++skips_;suppress_[c]=true;suppressLevel_[c]=level;return;
        }
        skipUntil_[c]=start+length;
        const auto end=start+length-1;
        if(start<3) { ++skips_;return; }
        const double sign=level>0?1:-1;
        const double y0=sample(start-1,c)*sign,y1=sample(end+1,c)*sign;
        const double l2=sample(start-2,c)*sign,l3=sample(start-3,c)*sign;
        const double r2=sample(end+2,c)*sign,r3=sample(end+3,c)*sign;
        const double p=std::abs(level),tol=tolerance(level);
        const double slopeL=y0-l2,slopeR=y1-r2;
        // Real shoulders must approach/recede, with finite differences much
        // larger than the near-flat tolerance. Reject square pulses, DC and
        // the naturally flat summit of a smooth, very low-frequency peak.
        if(y0>=p-tol||y1>=p-tol) { ++skips_;return; }
        if(slopeL<=8*tol||slopeR<=8*tol||
           l2<=l3||r2<=r3||y0-l2>4*(l2-l3)||y1-r2>4*(r2-r3)) {
            if(algorithm!=1||!predictClip(start,length,c,sign,p,y0,y1)) ++skips_;
            return;
        }
        const double distance=length+1;
        const double m0=1.5*y0-2*l2+0.5*l3;
        const double m1=-1.5*y1+2*r2-0.5*r3;
        double omega=0,sineCoefficient=0;
        if(algorithm==1&&!sinusoid(start,end,c,sign,p,y0,y1,distance,omega,sineCoefficient)) {
            if(!predictClip(start,length,c,sign,p,y0,y1)) ++skips_;
            return;
        }
        // Validate the complete proposed patch before changing any ring slot.
        // The estimate_ ring is only written after this pass succeeds. Cap
        // inferred peaks at 4x the plateau; dry audio is never hard-limited.
        bool changes=false;
        for(int k=1;k<=length;++k) {
            const double value=prediction(k,distance,y0,y1,m0,m1,algorithm,omega,sineCoefficient);
            if(!std::isfinite(value)||value<0||value>4*p) { ++skips_;return; }
            if(value>std::abs(sample(start+k-1,c))+tol) changes=true;
        }
        if(!changes) { ++skips_;return; }
        for(int k=1;k<=length;++k) {
            const auto t=start+k-1;
            const double value=prediction(k,distance,y0,y1,m0,m1,algorithm,omega,sineCoefficient);
            // Do not lower an observed hard-clip lower bound. No shoulder,
            // neighbouring transient or opposite channel is rewritten.
            estimate_[slot(t)][c]=boundedFloat(sign*std::max(std::abs(sample(t,c)),value));
        }
    }
    bool sinusoid(std::int64_t start,std::int64_t end,std::size_t c,double sign,
                  double p,double y0,double y1,double distance,
                  double& omega,double& sineCoefficient) const noexcept {
        // Local constant-frequency, zero-centred sinusoid hypothesis. Estimate
        // cos(h*w) from x[n-h]+x[n+h]=2*cos(h*w)*x[n] on each shoulder.
        int left=0,right=0;
        const double margin=tolerance(p);
        for(int j=1;j<=context_&&start-j>=0;++j) {
            if(std::abs(sample(start-j,c))>=p-margin) break;
            ++left;
        }
        for(int j=1;j<=context_;++j) {
            if(std::abs(sample(end+j,c))>=p-margin) break;
            ++right;
        }
        const int h=(std::min(left,right)-1)/2;
        if(h<1) return false;
        const double a=sample(start-1-h,c)*sign;
        const double b=sample(end+1+h,c)*sign;
        const double den=2*(a*a+b*b);
        if(den<1.e-16) return false;
        const double cosine=(a*(y0+sample(start-1-2*h,c)*sign)+
                             b*(y1+sample(end+1+2*h,c)*sign))/den;
        if(cosine<=0||cosine>=1) return false;
        omega=std::acos(cosine)/h;
        const double span=omega*distance;
        if(span<1.e-5||span>0.95*pi) return false;
        const double denominator=std::sin(span);
        sineCoefficient=(y1-y0*std::cos(span))/denominator;
        // Independent intermediate points on BOTH shoulders must agree with
        // the proposed model. Complex/ambiguous material is left untouched.
        double error=0,energy=0;
        for(int side=0;side<2;++side) {
            const int available=side==0?left:right;
            for(int j=1;j<=available;++j) {
                const double k=side==0?1.0-j:distance+j-1.0;
                const double observed=sample(side==0?start-j:end+j,c)*sign;
                const double predicted=y0*std::cos(omega*k)+sineCoefficient*std::sin(omega*k);
                const double e=predicted-observed;
                if(std::abs(e)>0.025*p) return false;
                error+=e*e;energy+=observed*observed;
            }
        }
        return error<=std::max(1.e-18,energy*0.0001);
    }
    // More than one tone, or a busy shoulder. A real clip is entered and left about as fast as the sound around it
    // was moving; a plateau that starts with a jump out of something calmer is part of the sound and stays.
    bool predictClip(std::int64_t start,int length,std::size_t c,double sign,double p,double y0,double y1) noexcept {
        if(rate_<16000) return false; // a clip is only a sample or two there: nothing to go by
        double left=0,right=0;
        const int reach=8*step_;
        for(int j=1;j<=reach;++j) {
            left=std::max(left,std::abs(sample(start-j,c)-sample(start-j-1,c)));
            right=std::max(right,std::abs(sample(start+length-1+j,c)-sample(start+length+j,c)));
        }
        if(p-y0>3*left||p-y1>3*right||!predicted(start,length,c,sign,p)) return false;
        const double share=trust(c,start,length,sign,p);
        if(share<leastTrust) return false;
        for(int k=0;k<length;++k)
            estimate_[slot(start+k)][c]=boundedFloat(sign*(p+share*std::max(0.,patch_[static_cast<std::size_t>(k)]-p)));
        return true;
    }
    // How much of a predicted peak to believe. In music that was squashed before it was clipped the real peaks are far
    // lower than the sound around them suggests, and a full repair ends further from the song than the clip was. So the
    // predictor is tried all the time on peaks that were NOT clipped, where the answer is known (practise), and a real
    // clip gets the share it got right there. Without any practice yet, only a sound the model describes well (steady
    // tones) is repaired, as far as the slopes at the edges carry.
    double trust(std::size_t c,std::int64_t start,int length,double sign,double p) const noexcept {
        const auto& high=practice_[c][0];const auto& low=practice_[c][1];
        // a fifth is believed before there is any practice; lower peaks set the start, high ones decide
        const auto learned=[](const Practice& known,double first,double peaks){
            const double typical=known.count>0?std::max(known.predicted/known.count,1.e-12):1;
            return std::clamp((known.cross+first*peaks*typical)/(known.predicted+peaks*typical),0.,1.);};
        const double plain=learned(high,learned(low,0.2,3),8);
        const double cross=high.cross+low.cross,guessed=high.predicted+low.predicted,real=high.truth+low.truth;
        const double fit=high.count+low.count>=3?cross*cross/std::max(guessed*real,1.e-30):0;
        const double exact=std::clamp((fit-0.92)/0.06,0.,1.);
        double top=0;
        for(int k=0;k<length;++k) top=std::max(top,patch_[static_cast<std::size_t>(k)]-p);
        const auto edge=[&](int side){const auto t=side<0?start-1:start+length;
            return std::max(p-sample(t,c)*sign,(sample(t,c)-sample(t+side,c))*sign);};
        const double slope=std::max(0.,std::min(edge(-1),edge(1)));
        // Hits its practice peaks within a few percent: believed in full. Otherwise half of what it learned, and no more
        // than the slopes at the edges can carry.
        double share=0.5*plain; // the clipped peaks are the highest ones, squashed more than those it practised on
        if(top>0) share=std::min(share,0.75*slope*(length+1)/4/top);
        share+=exact*(plain-share);
        const double unexplained=std::log10(std::max(left_[c],1.e-12));
        double sure=(-5-unexplained)/2;
        if(high.count+low.count==0) {
            // no more than a curve that leaves the clip as steeply as the sound goes in and out of it
            const auto climb=[&](int side,int k){const auto t=(side<0?start-1:start+length)+side*k;
                return (sample(t,c)-sample(t+side,c))*sign;};
            const double steep=std::min(2*climb(-1,0)-climb(-1,1),2*climb(1,0)-climb(1,1));
            sure=std::min((-2.4-unexplained)/0.7,top>0?steep*(length+1)/4/top:0.);
        }
        sure=std::clamp(sure,0.,1.);
        return share+(1-share)*sure;
    }
    void practise(std::int64_t start,std::size_t c,double threshold,int maximum) noexcept {
        if(rate_<16000||start<3||start<nextPractice_[c]||work_<workReserve_*0.5) return;
        const double p=level_[c]>0?level_[c]:threshold,here=sample(start,c),before=sample(start-1,c);
        const double sign=here>0?1:-1;
        if(here*sign<0.3*p||before*sign>=here*sign) return;
        // the peak this half wave is climbing to
        double top=here*sign;
        for(int k=1;k<=maximum;++k) { const double x=sample(start+k,c)*sign;if(x<=0) break;top=std::max(top,x); }
        const double limit=top*(deep_[c]?0.75:0.9);
        if(top<0.4*p||top>=p-tolerance(p)||here*sign<limit||before*sign>=limit) return;
        int length=1;
        while(length<=maximum&&sample(start+length,c)*sign>=limit) ++length;
        if(length<3||length>maximum) return;
        const std::size_t which=top>=0.8*p?0:1;
        nextPractice_[c]=start+static_cast<std::int64_t>(rate_*(which==0?0.005:0.02));deep_[c]=!deep_[c];
        const auto model=filter_[c];const auto age=modelAge_[c];const auto left=left_[c];
        modelAge_[c]=-1;
        if(predicted(start,length,c,sign,limit)) {
            auto& known=practice_[c][which];
            double cross=0,square=0,truth=0;
            for(int k=0;k<length;++k) {
                const double guess=std::max(0.,patch_[static_cast<std::size_t>(k)]-limit)/top,real=(sample(start+k,c)*sign-limit)/top;
                cross+=guess*real;square+=guess*guess;truth+=real*real;
            }
            known.cross=known.cross*0.995+cross;known.predicted=known.predicted*0.995+square;
            known.truth=known.truth*0.995+truth;known.count=known.count*0.995+1;
        }
        filter_[c]=model;modelAge_[c]=age;left_[c]=left;
    }
    // The sound around the clip as an autoregressive model (Burg), and the clipped samples as the values that
    // fit that model best with everything known around them (least squares). Other clips in reach are solved
    // along with this one, so they do not pull the result down. Above 48 kHz every step_-th sample is one
    // problem and the phases are solved one by one. Bounded work, no allocation. patch_ gets |value|.
    bool predicted(std::int64_t start,int length,std::size_t c,double sign,double p) noexcept {
        // The work allowed is counted in samples, never in clock time, so the result is always the same. When
        // clips come faster than that (heavily clipped noise at 192 kHz), the rest are skipped and counted.
        if(length>static_cast<int>(patch_.size())||work_<=0) return false;
        // Clips that follow within 5 ms share one model.
        const bool fresh=modelAge_[c]<0||start-modelAge_[c]>=static_cast<std::int64_t>(modelHold)*step_;
        bool rises=false;
        for(int phase=0;phase<step_&&phase<length;++phase) {
            const int missing=(length-phase+step_-1)/step_;
            if(missing>maximumUnknown) return false;
            if(fresh&&phase==0) {
                if(!gather(start,missing,c,p,behind_,ahead_)) return false;
                charge();work_-=8.*maximumOrder*total_;
                if(!model(c)||!fill(c)||!model(c)) return false;
                modelAge_[c]=start;
            }
            if(!gather(start+phase,missing,c,p,2*maximumOrder,std::min(ahead_,2*maximumOrder))) return false;
            charge();
            if(!fill(c)) return false;
            for(int k=0;k<missing;++k) {
                const double value=static_cast<double>(sound_[static_cast<std::size_t>(first_+k)])*sign;
                if(!std::isfinite(value)||value>4*p) return false;
                rises=rises||value>p+tolerance(p);
                patch_[static_cast<std::size_t>(phase+k*step_)]=std::max(0.,value);
            }
        }
        return rises;
    }
    void charge() noexcept { work_-=8.*total_+unknowns_*(0.5*maximumOrder*maximumOrder+4.*maximumOrder); }
    // sound_: `before` known samples, the clip, `after` samples. Before the clip: as repaired. After it: as it came
    // in, with the clips in it marked as unknown too.
    bool gather(std::int64_t start,int missing,std::size_t c,double p,int before,int after) noexcept {
        first_=before;total_=before+missing+after;unknowns_=0;
        const double top=p-tolerance(p);
        for(int i=0;i<total_;++i) {
            const auto t=start+static_cast<std::int64_t>(i-before)*step_;
            const auto index=static_cast<std::size_t>(i);
            bool unknown=i>=before&&i<before+missing;
            if(i<before) sound_[index]=t<0||position_-t>=static_cast<std::int64_t>(ringSize_)?0.f:estimate_[slot(t)][c];
            else {
                sound_[index]=dry_[slot(t)][c];
                if(!unknown&&std::abs(static_cast<double>(sound_[index]))>=top) {
                    const double level=sound_[index];
                    unknown=flat(sample(t-1,c),level)||(t<position_&&flat(sample(t+1,c),level));
                }
            }
            clipped_[index]=0;
            if(unknown) {
                if(unknowns_==maximumUnknown) { total_=i;break; }
                clipped_[index]=1;unknown_[static_cast<std::size_t>(unknowns_++)]=i;
            }
        }
        return total_>=before+missing;
    }
    // Burg's method, then the autocorrelation of the prediction filter.
    bool model(std::size_t c) noexcept {
        const int order=std::min(maximumOrder,total_/4);
        std::array<double,maximumOrder+1> a{},previous{};
        a[0]=1;
        double power=0;
        for(int i=0;i<total_;++i) { const auto k=static_cast<std::size_t>(i);forward_[k]=backward_[k]=sound_[k];power+=static_cast<double>(sound_[k])*sound_[k]; }
        if(power<1.e-12) return false;
        double left=1; // the part of the sound the model cannot predict
        for(int m=1;m<=order;++m) {
            // backward_[i] belongs to sample i+m-1 here, so nothing has to be moved between orders.
            float* f=forward_.data()+m;float* b=backward_.data();
            const int n=total_-m;
            std::array<float,8> top{},bottom{};
            int i=0;
            for(;i+8<=n;i+=8) for(int j=0;j<8;++j) {
                const float x=f[i+j],y=b[i+j];
                top[static_cast<std::size_t>(j)]+=x*y;bottom[static_cast<std::size_t>(j)]+=x*x+y*y;
            }
            for(;i<n;++i) { top[0]+=f[i]*b[i];bottom[0]+=f[i]*f[i]+b[i]*b[i]; }
            double over=0,under=1.e-9*power;
            for(int j=0;j<8;++j) { over+=top[static_cast<std::size_t>(j)];under+=bottom[static_cast<std::size_t>(j)]; }
            const double k=-2*over/under;
            const float kf=static_cast<float>(k);
            previous=a;
            for(int j=1;j<=m;++j) a[static_cast<std::size_t>(j)]=previous[static_cast<std::size_t>(j)]+k*previous[static_cast<std::size_t>(m-j)];
            left*=std::max(0.,1-k*k);
            for(int j=0;j<n;++j) { const float x=f[j],y=b[j];f[j]=x+kf*y;b[j]=y+kf*x; }
        }
        for(int lag=0;lag<=maximumOrder;++lag) {
            double sum=0;
            for(int i=0;i+lag<=maximumOrder;++i) sum+=a[static_cast<std::size_t>(i)]*a[static_cast<std::size_t>(i+lag)];
            filter_[c][static_cast<std::size_t>(lag)]=sum;
        }
        left_[c]=left;
        return true;
    }
    // Solve for the clipped samples (Cholesky; samples further apart than the model's order do not meet).
    bool fill(std::size_t c) noexcept {
        const auto& b=filter_[c];
        const auto at=[&](int row,int column)->double& { return matrix_[static_cast<std::size_t>(row*maximumUnknown+column)]; };
        for(int r=0;r<unknowns_;++r) {
            const int i=unknown_[static_cast<std::size_t>(r)];
            for(int q=0;q<=r;++q) { const int lag=i-unknown_[static_cast<std::size_t>(q)];at(r,q)=lag<=maximumOrder?b[static_cast<std::size_t>(lag)]:0; }
            at(r,r)+=1.e-9*b[0];
            double sum=0;
            for(int j=std::max(0,i-maximumOrder);j<=std::min(total_-1,i+maximumOrder);++j)
                if(!clipped_[static_cast<std::size_t>(j)]) sum-=b[static_cast<std::size_t>(std::abs(j-i))]*sound_[static_cast<std::size_t>(j)];
            answer_[static_cast<std::size_t>(r)]=sum;
        }
        for(int r=0;r<unknowns_;++r) {
            int begin=0;
            while(unknown_[static_cast<std::size_t>(r)]-unknown_[static_cast<std::size_t>(begin)]>maximumOrder) ++begin;
            for(int q=begin;q<=r;++q) {
                double sum=at(r,q);
                for(int k=begin;k<q;++k) sum-=at(r,k)*at(q,k);
                if(r==q) { if(!(sum>0)) return false;at(r,r)=std::sqrt(sum); } else at(r,q)=sum/at(q,q);
            }
            double sum=answer_[static_cast<std::size_t>(r)];
            for(int k=begin;k<r;++k) sum-=at(r,k)*answer_[static_cast<std::size_t>(k)];
            answer_[static_cast<std::size_t>(r)]=sum/at(r,r);
        }
        for(int r=unknowns_-1;r>=0;--r) {
            double sum=answer_[static_cast<std::size_t>(r)];
            for(int k=r+1;k<unknowns_&&unknown_[static_cast<std::size_t>(k)]-unknown_[static_cast<std::size_t>(r)]<=maximumOrder;++k)
                sum-=at(k,r)*answer_[static_cast<std::size_t>(k)];
            answer_[static_cast<std::size_t>(r)]=sum/at(r,r);
            sound_[static_cast<std::size_t>(unknown_[static_cast<std::size_t>(r)])]=static_cast<float>(answer_[static_cast<std::size_t>(r)]);
        }
        return true;
    }
    static double prediction(int k,double d,double y0,double y1,double m0,double m1,
                             int algorithm,double omega,double sineCoefficient) noexcept {
        if(algorithm==1) return y0*std::cos(omega*k)+sineCoefficient*std::sin(omega*k);
        const double t=k/d,t2=t*t,t3=t2*t;
        return (2*t3-3*t2+1)*y0+(t3-2*t2+t)*d*m0+
               (-2*t3+3*t2)*y1+(t3-t2)*d*m1;
    }
    void publish(float outputPeak,float correctionPeak,float active) noexcept {
        clipEvents.store(clips_,std::memory_order_relaxed);
        repairedSamples.store(repairs_,std::memory_order_relaxed);
        skippedEvents.store(skips_,std::memory_order_relaxed);
        peak.store(outputPeak,std::memory_order_relaxed);
        repairPeak.store(correctionPeak,std::memory_order_relaxed);
        activity.store(active,std::memory_order_relaxed);
    }
    struct Practice { double cross=0,predicted=0,truth=0,count=0; };
    static constexpr double leastTrust=0.05;
    std::array<std::array<Practice,2>,2> practice_{};
    std::array<double,2> level_{},left_{{1,1}};
    std::array<std::int64_t,2> nextPractice_{};
    std::array<bool,2> deep_{};
    static constexpr int maximumOrder=48,maximumUnknown=96,modelHold=240;
    static constexpr double workPerSecond=6.0e8;
    double work_=0,workReserve_=0,workPerSample_=0;
    int step_=1,behind_=1,ahead_=1,first_=0,total_=0,unknowns_=0;
    std::vector<float> sound_,forward_,backward_;
    std::vector<double> answer_,matrix_,patch_;
    std::vector<int> unknown_;
    std::vector<std::uint8_t> clipped_;
    std::array<std::array<double,maximumOrder+1>,2> filter_{};
    std::array<std::int64_t,2> modelAge_{-1,-1};
    double rate_=48000;
    int delay_=288,context_=36;
    bool validRate_=false;
    std::size_t ringSize_=0;
    std::int64_t position_=0;
    std::array<std::int64_t,2> skipUntil_{};
    std::array<bool,2> suppress_{};
    std::array<double,2> suppressLevel_{};
    std::vector<Pair> dry_,estimate_;
    Settings settings_{};
    Ramp amount_,output_,enabled_,listen_;
    std::uint64_t clips_=0,repairs_=0,skips_=0;
};
} // namespace hem
