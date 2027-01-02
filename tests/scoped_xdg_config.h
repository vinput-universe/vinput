#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdlib.h> // setenv, unsetenv
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

#include "common/utils/path_utils.h"

namespace vinput::test {

class ScopedXdgConfigDir {
public:
  explicit ScopedXdgConfigDir(std::string_view prefix, const char* env_var = "XDG_CONFIG_HOME")
      : env_var_(env_var) {
    if (const char* prev = std::getenv(env_var_.c_str()); prev != nullptr) {
      had_prev_ = true;
      prev_ = prev;
    }
    dir_ = std::filesystem::temp_directory_path() /
           (std::string(prefix) + "_" + std::to_string(static_cast<long>(getpid())));
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
    std::filesystem::create_directories(dir_ / "vinput", ec);
    setenv(env_var_.c_str(), dir_.c_str(), 1);
  }

  ScopedXdgConfigDir(const ScopedXdgConfigDir&) = delete;
  ScopedXdgConfigDir& operator=(const ScopedXdgConfigDir&) = delete;
  ScopedXdgConfigDir(ScopedXdgConfigDir&&) = delete;
  ScopedXdgConfigDir& operator=(ScopedXdgConfigDir&&) = delete;

  ~ScopedXdgConfigDir() {
    if (had_prev_) {
      setenv(env_var_.c_str(), prev_.c_str(), 1);
    } else {
      unsetenv(env_var_.c_str());
    }
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  static void WriteLocalI18n(std::string_view json_content) {
    std::ofstream out(vinput::path::VinputConfigDir() / "i18n.local.json");
    out << json_content;
  }

private:
  std::string env_var_;
  std::filesystem::path dir_;
  bool had_prev_ = false;
  std::string prev_;
};

class ScopedXdgSandbox {
public:
  explicit ScopedXdgSandbox(std::string_view prefix)
      : config_(std::string(prefix) + "_config", "XDG_CONFIG_HOME"),
        cache_(std::string(prefix) + "_cache", "XDG_CACHE_HOME"),
        data_(std::string(prefix) + "_data", "XDG_DATA_HOME") {}

  ScopedXdgSandbox(const ScopedXdgSandbox&) = delete;
  ScopedXdgSandbox& operator=(const ScopedXdgSandbox&) = delete;
  ScopedXdgSandbox(ScopedXdgSandbox&&) = delete;
  ScopedXdgSandbox& operator=(ScopedXdgSandbox&&) = delete;
  ~ScopedXdgSandbox() = default;

private:
  ScopedXdgConfigDir config_;
  ScopedXdgConfigDir cache_;
  ScopedXdgConfigDir data_;
};

} // namespace vinput::test
