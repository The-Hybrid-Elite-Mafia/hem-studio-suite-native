#include "../Source/SessionState.h"
#include "../Source/Systems/PresetManager.h"
#include "../Source/Systems/NativeProcessorState.h"
#include <cmath>
#include <iostream>
#include <stdexcept>
static void require(bool b,const char* message){if(!b)throw std::runtime_error(message);}
// The app saves an insert as one whole state (NativeProcessorState): the modules that own files (Drum Replacer, Amp &
// Cabinet, Reference Match) keep more than knobs. This test still called the older knobs-only capture for them, which
// refuses them, so it had stopped at the first one since they joined the registry.
static void checked(const juce::Result& result){if(result.failed())throw std::runtime_error(result.getErrorMessage().toStdString());}
static hem::NativeProcessorSnapshot whole(hem::ModuleProcessor& p){hem::NativeProcessorSnapshot out;checked(hem::NativeProcessorState::capture(p,out));return out;}
static std::unique_ptr<hem::ModuleProcessor> restored(const hem::SlotSnapshot& slot){
    hem::NativeRestoreContext context;context.sampleRate=48000;context.blockSize=256;std::unique_ptr<hem::ModuleProcessor> out;
    checked(hem::NativeProcessorState::restoreUnpublished(hem::PluginRegistry::create(slot.pluginId),slot,context,out));return out;}
// Everything must come back. Numbers are compared as numbers, to a millionth: Reference Match writes a restored 0.0 as 0,
// and a new De-Reverb has its TAIL at 60.000004 (the nearest step of the range), restored as 60.
static bool sameTree(const juce::ValueTree& a,const juce::ValueTree& b){
    if(a.getType()!=b.getType()||a.getNumProperties()!=b.getNumProperties()||a.getNumChildren()!=b.getNumChildren())return false;
    const auto numeric=[](const juce::String& text){return text.isNotEmpty()&&text.containsOnly("0123456789.-+e");};
    for(int i=0;i<a.getNumProperties();++i){const auto name=a.getPropertyName(i);if(!b.hasProperty(name))return false;
        const auto x=a[name].toString(),y=b[name].toString();if(x!=y&&!(numeric(x)&&numeric(y)&&std::abs(x.getDoubleValue()-y.getDoubleValue())<=1.e-6*std::abs(x.getDoubleValue())))return false;}
    for(int i=0;i<a.getNumChildren();++i)if(!sameTree(a.getChild(i),b.getChild(i)))return false;
    return true;}
static bool same(hem::ModuleProcessor& p,const hem::SlotSnapshot& slot){
    const auto now=whole(p);
    return now.native.has_value()==slot.native.has_value()&&now.matchProfile.has_value()==slot.matchProfile.has_value()
        &&sameTree(now.parameters,slot.parameters)&&(!slot.matchProfile||sameTree(*now.matchProfile,*slot.matchProfile));}
int main(){juce::ScopedJuceInitialiser_GUI juceRuntime;
 try{
    const auto file=juce::File::getSpecialLocation(juce::File::tempDirectory).getNonexistentChildFile("hem-session-test",".hem.xml");
    const auto irFile=file.withFileExtension("ir.wav");
    { auto stream=irFile.createOutputStream();require(stream!=nullptr,"Cannot create session IR fixture");
      juce::WavAudioFormat format;auto writer=std::unique_ptr<juce::AudioFormatWriter>(format.createWriterFor(stream.get(),48000,2,24,{},0));
      require(writer!=nullptr,"Cannot encode session IR fixture");stream.release();juce::AudioBuffer<float> ir(2,128);ir.clear();ir.setSample(0,0,.5f);ir.setSample(1,1,.25f);
      require(writer->writeFromAudioSampleBuffer(ir,0,128),"Cannot write session IR fixture"); }
    hem::SessionSnapshot s;s.inputDb=-3;s.outputDb=-6;s.positionSeconds=123.5;s.looping=true;
    hem::MonitorProcessor monitor;s.monitorParameters=hem::SessionState::captureParameters(monitor);
    std::vector<const hem::PluginRegistry::Entry*> inserts;
    for(const auto& entry:hem::PluginRegistry::entries())if(!entry.monitoringOnly&&entry.realtimeInsert)inserts.push_back(&entry); // the offline clip tools are not inserts
    for(size_t t=0;t<13;++t){auto& track=s.tracks[t];track.gainDb=-float(t);track.muted=(t%2)==0;track.solo=t==4;track.name="Track "+juce::String(int(t)+1);
        for(size_t j=0;j<8;++j){auto& slot=track.slots[j];const auto& entry=*inserts[(t*8+j)%inserts.size()];slot.pluginId=entry.id;slot.bypassed=(j%2)==1;auto p=entry.create();
            require(hem::PluginRegistry::idFor(*p)==entry.id,"Registry persistence ID mismatch");
            auto set=[&](const char* id,float value){auto* parameter=p->state.getParameter(id);require(parameter!=nullptr,"Missing new-module session parameter");parameter->setValueNotifyingHost(parameter->convertTo0to1(value));};
            if(auto* convolution=dynamic_cast<hem::ConvolutionReverbProcessor*>(p.get())){require(convolution->loadIRFileOffThread(irFile).wasOk(),"Cannot load real session IR");set("mix",33);set("irSize",125);}
            if(slot.pluginId=="algorithmic-reverb"){set("algorithm",2);set("decay",3.5f);}
            if(slot.pluginId=="chorus-flanger-phaser"){set("mode",1);set("sync",1);set("rate",.75f);}
            if(slot.pluginId=="rotary-tremolo-autopan"){set("shape",2);set("ramp",2.25f);}
            static_cast<hem::NativeProcessorSnapshot&>(slot)=whole(*p);
        }
    }
    hem::SessionState::save(s,file);auto recalled=hem::SessionState::load(file);
    require(recalled.inputDb==s.inputDb&&recalled.positionSeconds==123.5&&recalled.looping,"Master state round trip");
    for(size_t t=0;t<13;++t){const auto& a=s.tracks[t];const auto& b=recalled.tracks[t];require(a.gainDb==b.gainDb&&a.muted==b.muted&&a.solo==b.solo,"Track state round trip");
        for(size_t j=0;j<8;++j){require(a.slots[j].pluginId==b.slots[j].pluginId&&a.slots[j].bypassed==b.slots[j].bypassed,"Insert order round trip");auto p=restored(b.slots[j]);require(same(*p,a.slots[j]),"Parameter round trip");}}
    auto rejected=[&](juce::ValueTree tree){try{hem::SessionState::decode(tree,file);}catch(const std::exception&){return true;}return false;};
    auto tree=hem::SessionState::encode(s,file);tree.setProperty("version",999,nullptr);require(rejected(tree),"Unknown version accepted");
    tree=hem::SessionState::encode(s,file);tree.getChild(1).setProperty("gainDb",999,nullptr);require(rejected(tree),"Invalid gain accepted");
    tree=hem::SessionState::encode(s,file);tree.getChild(2).setProperty("index",0,nullptr);require(rejected(tree),"Duplicate track accepted");
    tree=hem::SessionState::encode(s,file);tree.getChild(1).getChild(0).setProperty("pluginId","missing-plugin",nullptr);require(rejected(tree),"Unknown plugin accepted");
    tree=hem::SessionState::encode(s,file);tree.getChild(1).setProperty("source",file.getFileName()+"-missing.wav",nullptr);require(rejected(tree),"Missing stem silently accepted");
    hem::SipaProcessor processor;auto values=hem::SessionState::captureParameters(processor);values.getChild(0).setProperty("value",999999,nullptr);bool bad=false;try{hem::SessionState::restoreParameters(processor,values);}catch(const std::exception&){bad=true;}require(bad,"Invalid plugin value accepted");
    hem::InsertChain chain;chain.prepare(96000,256);auto node=chain.stageNode(std::make_unique<hem::SipaProcessor>(),96000,256,chain.slotLatency());chain.installInitial(7,std::move(node),true);require(chain.activeProcessor(7)&&chain.isBypassed(7)&&!chain.isBusy(7),"Staged chain installation failed");
    auto json=file.withFileExtension("json");hem::PresetManager::save(s,json);auto jsonState=hem::PresetManager::load(json);
    require(jsonState.outputDb==s.outputDb&&jsonState.tracks[12].slots[7].pluginId==s.tracks[12].slots[7].pluginId,"JSON session round trip");
    for(size_t t=0;t<13;++t)for(size_t j=0;j<8;++j){auto p=restored(jsonState.tracks[t].slots[j]);require(same(*p,s.tracks[t].slots[j]),"JSON parameter round trip");}
    require(irFile.deleteFile(),"Cannot remove owned IR fixture for missing-resource test");
    auto unavailable=hem::PresetManager::load(json);bool checkedMissingIR=false;
    for(const auto& track:unavailable.tracks)for(const auto& slot:track.slots)if(slot.pluginId=="convolution-reverb"){
        auto p=hem::PluginRegistry::create(slot.pluginId);hem::SessionState::restoreParameters(*p,slot.parameters);
        auto* convolution=dynamic_cast<hem::ConvolutionReverbProcessor*>(p.get());require(convolution!=nullptr,"Real convolution registry identity missing");
        const auto resource=convolution->resourceInfo();require(!resource.ready&&resource.path==irFile.getFullPathName()&&resource.status.containsIgnoreCase("missing"),"Missing IR did not retain explicit unavailable resource state");
        require(hem::SessionState::captureParameters(*p).isEquivalentTo(slot.parameters),"Unavailable IR metadata did not survive session recall");checkedMissingIR=true;
    }
    require(checkedMissingIR,"Registry session fixture never exercised convolution resource persistence");
    require(hem::PresetManager::list(json.getParentDirectory()).contains(json),"Preset listing omitted JSON");
    require(hem::PresetManager::rename(json,"../bad").failed(),"Invalid rename accepted");
    require(hem::PresetManager::remove(json).wasOk()&&!json.existsAsFile(),"Preset deletion failed");
    int withFiles=0;for(const auto& track:s.tracks)for(const auto& slot:track.slots)withFiles+=slot.native.has_value();require(withFiles>=3,"No module with its own files was covered");
    file.deleteFile();std::cout<<"PASS: 13 x 8 XML/JSON state, all registered processor parameters, real IR path/hash recall and explicit missing-resource state, schema rejection, missing-stem rejection, staged routing\n";
 }catch(const std::exception& e){std::cerr<<"FAIL: "<<e.what()<<'\n';return 1;}return 0;}
