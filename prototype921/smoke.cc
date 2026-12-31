#include <iostream>
#include <sherpa-onnx/c-api/cxx-api.h>
int main() {
  std::cout << "GLIBCXX_USE_CXX11_ABI=" << _GLIBCXX_USE_CXX11_ABI
            << " version=" << SherpaOnnxGetVersionStr() << std::endl;
  sherpa_onnx::cxx::OfflineRecognizerConfig c;
  c.model_config.transducer.encoder = "/tmp/nonexistent-smoke-encoder-model-long-name.onnx";
  auto r = sherpa_onnx::cxx::OfflineRecognizer::Create(c);
  std::cout << "invalid config returns null=" << (r.Get() == nullptr) << std::endl;
  return r.Get() != nullptr;
}
