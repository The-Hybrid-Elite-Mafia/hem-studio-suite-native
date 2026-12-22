#include <JuceHeader.h>
#include "../Source/InsertChain.h"
#include "../Source/Plugins/PluginRegistry.h"
#include <iostream>
#include <stdexcept>
static void require(bool b,const char* s){if(!b)throw std::runtime_error(s);}
int main(){juce::ScopedJuceInitialiser_GUI init;try{
 hem::InsertChain chain;constexpr int block=256;chain.prepare(96000,block);std::array<float,block> l{},r{};
 auto render=[&](int blocks){for(int k=0;k<blocks;++k){l.fill(.05f);r.fill(.05f);chain.process(l.data(),r.data(),block);for(float x:l)require(std::isfinite(x),"Non-finite rack output");}};
 render(40);require(std::abs(l.back()-.05f)<1e-6f,"Empty rack is not delayed unity");
 for(int slot=0;slot<8;++slot){auto p=chain.stageNode(hem::createModule(slot),96000,block,chain.slotLatency());require(chain.publish(slot,std::move(p)),"Insertion rejected");render(40);require(!chain.isBusy(slot),"Insertion never completed");require(chain.activeProcessor(slot)!=nullptr,"Processor missing");}
 render(40);require(std::abs(l.back()-.05f)<1e-5f,"Neutral loaded chain not unity");
 for(int i=0;i<8;++i)chain.bypass(i,true);render(40);require(std::abs(l.back()-.05f)<1e-6f,"Bypass altered gain");
 auto* eq=chain.activeProcessor(1);auto* parameter=eq->state.getParameter("mudGain");parameter->setValueNotifyingHost(parameter->convertTo0to1(-7));juce::MemoryBlock state;eq->getStateInformation(state);
 auto copy=hem::createModule(1);copy->setStateInformation(state.getData(),int(state.getSize()));require(std::abs(copy->state.getRawParameterValue("mudGain")->load()+7)<1e-6f,"State roundtrip failed");
 require(chain.publish(0,chain.stageNode(std::move(copy),96000,block,chain.slotLatency())),"Replacement rejected");render(40);auto retired=chain.collectRetired(0);require(retired!=nullptr,"Old node not retired");retired.reset();
 require(chain.publish(0,nullptr),"Remove rejected");render(40);retired=chain.collectRetired(0);require(retired!=nullptr&&!chain.activeProcessor(0),"Removal failed");retired.reset();
 auto* before=chain.activeProcessor(4);auto* other=chain.activeProcessor(5);
 require(chain.swapSlotsStopped(4,5),"Stopped reorder rejected");require(chain.activeProcessor(5)==before&&chain.activeProcessor(4)==other,"Reorder lost processor identity");
 for(const auto& entry:hem::PluginRegistry::entries()){
 auto p=hem::PluginRegistry::create(entry.id);require(p!=nullptr,"Registry factory failed");
 juce::MemoryBlock bytes;p->getStateInformation(bytes);p->setStateInformation(bytes.getData(),int(bytes.getSize()));
 }

 for(const auto& entry:hem::PluginRegistry::entries()){
 if(entry.monitoringOnly)continue; if(!entry.realtimeInsert){bool refused=false;try{chain.stageNode(entry.create(),96000,block,chain.slotLatency());}catch(const std::invalid_argument&){refused=true;}require(refused,"Offline operation entered a track insert");continue;}
 require(chain.publish(0,chain.stageNode(entry.create(),96000,block,chain.slotLatency())),"Registry insert rejected");
 chain.bypass(0,false);render(80);auto old=chain.collectRetired(0);old.reset();
 require(chain.activeProcessor(0)!=nullptr,"Finishing processor missing");
 require(std::abs(l.back()-.05f)<1.e-5f,"Finishing processor not latency-compensated unity");
 }
 bool rejected=false;try{chain.stageNode(hem::PluginRegistry::create("monitor-eq"),96000,block,chain.slotLatency());}catch(const std::invalid_argument&){rejected=true;}
 require(rejected,"Monitor EQ entered a track insert");
 chain.release();chain.prepare(48000,128);render(80);require(std::isfinite(l.back()),"Rate restart failed");
 // Vocal De-Reverb needs 21 to 23 ms; the rack used to refuse it. It borrows room from the other slots and the
 // rack's total delay must not move by a single sample.
 {
  auto deReverb=[]{auto p=hem::PluginRegistry::create("vocal-de-reverb");require(p!=nullptr,"De-Reverb missing");for(const char* id:{"reduction"}){auto* q=p->state.getParameter(id);q->setValueNotifyingHost(q->convertTo0to1(0));}return p;};
  auto passes=[](hem::InsertChain& c,int size,const char* message){
   std::vector<float> a(static_cast<size_t>(size)),b(a.size());const int total=c.latencySamples();std::vector<float> out;
   for(int k=0;k<total*3/size+2;++k){std::fill(a.begin(),a.end(),0.f);std::fill(b.begin(),b.end(),0.f);if(k==0){a[3]=.5f;b[3]=-.25f;}c.process(a.data(),b.data(),size);out.insert(out.end(),a.begin(),a.end());}
   for(size_t i=0;i<out.size();++i)require(std::abs(out[i]-(i==size_t(total+3)?.5f:0.f))<2.e-5f,message);};
  auto run=[](hem::InsertChain& c,int size,int samples,float& smallest){std::vector<float> a(static_cast<size_t>(size)),b(a.size());smallest=1;for(int k=0;k<samples/size+1;++k){std::fill(a.begin(),a.end(),.05f);std::fill(b.begin(),b.end(),.05f);c.process(a.data(),b.data(),size);for(float x:a){require(std::isfinite(x)&&std::abs(x)<=.0501f,"De-Reverb rack made a jump");smallest=std::min(smallest,x);}}return a.back();};
  for(double rate:{44100.,48000.,88200.,96000.,192000.})for(int slot:{0,3,7}){
   hem::InsertChain c;c.prepare(rate,128);const int total=c.latencySamples();float low=0;
   require(c.publish(slot,c.stageNode(deReverb(),rate,128,c.slotLatency())),"De-Reverb refused while playing");
   run(c,128,int(rate*.4),low);require(!c.isBusy(slot)&&c.activeProcessor(slot)!=nullptr,"De-Reverb never arrived");
   require(std::abs(run(c,128,int(rate*.2),low)-.05f)<1.e-4f&&low>.0498f,"De-Reverb rack is not steady");
   require(c.latencySamples()==total,"Rack delay changed");
   std::vector<float> quiet(size_t(total)*4),quiet2(quiet.size());c.process(quiet.data(),quiet2.data(),int(quiet.size()));
   passes(c,128,"De-Reverb rack timing");c.bypass(slot,true);std::fill(quiet.begin(),quiet.end(),0.f);std::fill(quiet2.begin(),quiet2.end(),0.f);c.process(quiet.data(),quiet2.data(),int(quiet.size()));passes(c,128,"Bypassed De-Reverb rack timing");
   // A normal module still fits next to it, and so does a second De-Reverb; a third is refused and nothing changes.
   const int other=(slot+1)%8;require(c.publishStopped(other,c.stageNode(hem::PluginRegistry::create("smart-gate"),rate,128,c.slotLatency())),"Gate refused next to De-Reverb");
   require(c.publishStopped(other,nullptr),"Gate removal");c.collectRetired(other).reset();
   const int second=(slot+2)%8;require(c.publishStopped(second,c.stageNode(deReverb(),rate,128,c.slotLatency())),"Second De-Reverb refused");
   std::fill(quiet.begin(),quiet.end(),0.f);std::fill(quiet2.begin(),quiet2.end(),0.f);c.process(quiet.data(),quiet2.data(),int(quiet.size()));passes(c,128,"Two De-Reverbs timing");
   auto third=c.stageNode(deReverb(),rate,128,c.slotLatency());require(!c.hasRoomFor(other,third.get())&&!c.publish(other,std::move(third))&&!c.isBusy(other),"Third De-Reverb must be refused");
   require(c.swapSlotsStopped(slot,other),"Reorder with De-Reverb");std::fill(quiet.begin(),quiet.end(),0.f);std::fill(quiet2.begin(),quiet2.end(),0.f);c.process(quiet.data(),quiet2.data(),int(quiet.size()));passes(c,128,"Reordered De-Reverb timing");
   for(double next:{44100.,96000.}){c.prepare(next,64);passes(c,64,"De-Reverb after a device rate change");}
  }
  hem::InsertChain opened;opened.prepare(48000,256);opened.installInitial(2,opened.stageNode(deReverb(),48000,256,opened.slotLatency()),false);passes(opened,256,"Session with De-Reverb");
  float low=0;require(opened.publish(2,nullptr),"De-Reverb removal");run(opened,256,9600,low);opened.collectRetired(2).reset();run(opened,256,9600,low);
  require(std::abs(run(opened,256,9600,low)-.05f)<1.e-6f,"Rack after De-Reverb removal");
 }
 std::cout<<"PASS: eight inserts, unity, latency-aligned bypass, replacement, retirement, state roundtrip, removal, device-rate restart.\n";return 0;
 }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
