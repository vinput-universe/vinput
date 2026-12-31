// Throwaway: an offline transducer via Glaze + the upstream Nightly CXX11 binary.
#include <algorithm>
#include <filesystem>
#include <glaze/json/read.hpp>
#include <iostream>
#include <sherpa-onnx/c-api/cxx-api.h>
#include <string>
using namespace sherpa_onnx::cxx;
int main(){
  OfflineRecognizerConfig c;
  const std::string rec=R"({"decoding_method":"greedy_search","feat_config":{"sample_rate":16000,"feature_dim":80}})";
  const std::string model=R"({"transducer":{"encoder":"encoder.int8.onnx","decoder":"decoder.onnx","joiner":"joiner.int8.onnx"},"tokens":"tokens.txt","num_threads":2,"provider":"cpu"})";
  if(glz::read_json(c,rec)||glz::read_json(c.model_config,model))return 2;
  auto& t=c.model_config.transducer;
  for(auto* s:{&t.encoder,&t.decoder,&t.joiner,&c.model_config.tokens}){
    *s=std::filesystem::canonical(std::filesystem::path("/tmp/zh") / *s).string();
  }
  auto wave=ReadWave("/tmp/zh/test_wavs/0.wav");
  if(wave.samples.empty())return 3;
  auto r=OfflineRecognizer::Create(c);
  if(!r.Get())return 4;
  auto stream=r.CreateStream();
  if(!stream.Get())return 5;
  stream.AcceptWaveform(wave.sample_rate,wave.samples.data(),static_cast<int32_t>(wave.samples.size()));
  r.Decode(&stream);
  const auto result=r.GetResult(&stream);
  const auto n=result.tokens.size();
  std::cout<<"TinyASR zh-Hans text_bytes="<<result.text.size()<<" tokens="<<n<<" timestamps="<<result.timestamps.size()<<" durations="<<result.durations.size()<<" monotonic="<<std::is_sorted(result.timestamps.begin(),result.timestamps.end())<<std::endl;
  return result.text.empty()||!n||result.timestamps.size()!=n||!std::is_sorted(result.timestamps.begin(),result.timestamps.end());
}
