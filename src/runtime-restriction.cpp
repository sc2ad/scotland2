#include "runtime-restriction.hpp"
#include "elf-utils.hpp"
#include "linker_namespaces.hpp"
#include "log.h"

#ifdef __ANDROID__
#include <android/api-level.h>
#endif
#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

static const int kPageSize = getpagesize();
static const int kPageMask = ~(kPageSize - 1);

#define PAGE_START(addr) (kPageMask & addr)

namespace runtime_restriction {

using namespace elf_utils;

using get_soname_t = char const* (*)(soinfo* info);
using get_primary_namespace_t = android_namespace_t* (*)(soinfo* info);

std::unordered_map<uintptr_t, soinfo*>* g_soinfo_handles_map = nullptr;
get_soname_t get_soname = nullptr;
get_primary_namespace_t get_primary_namespace = nullptr;

android_namespace_t* mainNamespace = nullptr;

#ifdef __ANDROID__
// Android 10 uses a name pointer and two flags before the path vector.
// https://android.googlesource.com/platform/bionic/+/android-10.0.0_r47/linker/linker_namespaces.h
struct Android10Namespace {
  const char* name;
  bool isolated;
  bool greylist_enabled;
  std::vector<std::string> ld_library_paths;
};
static_assert(offsetof(Android10Namespace, ld_library_paths) == 16);
static Android10Namespace* android10Namespace = nullptr;
#endif

bool init(std::string_view modloaderFile) {
  if (mainNamespace == nullptr) {
    auto const* path = "/system/bin/linker64";
    int fd = open64(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
      LOG_ERROR("Failed to open dependency: {}: {}", path, std::strerror(errno));
      return false;
    }

    struct stat64 st {};
    if (fstat64(fd, &st) != 0) {
      LOG_ERROR("Failed to stat dependency: {}: {}", path, std::strerror(errno));
      return false;
    }
    size_t size = st.st_size;

    LOG_DEBUG("mmapping with size: {} on fd: {}", size, fd);
    // TODO: RAII-ify this
    void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);

    if (mapped == MAP_FAILED) {
      LOG_ERROR("Failed to mmap dependency: {}: {}", path, std::strerror(errno));
      return false;
    }

    std::span<uint8_t> f(static_cast<uint8_t*>(mapped), static_cast<uint8_t*>(mapped) + size);

    auto linkerBase = baseAddr("linker64");
    if (linkerBase == 0U) {
      LOG_ERROR("Failed to get base address for linker64");
      return false;
    }

    g_soinfo_handles_map = reinterpret_cast<std::unordered_map<uintptr_t, soinfo*>*>(
        linkerBase + reinterpret_cast<uintptr_t>(getSymbol(f, "__dl_g_soinfo_handles_map")));
    if (reinterpret_cast<uintptr_t>(g_soinfo_handles_map) == linkerBase) {
      LOG_ERROR("Failed to get symbol g_soinfo_handles_map");
      return false;
    }
    LOG_DEBUG("g_soinfo_handles_map: {}", fmt::ptr(g_soinfo_handles_map));
    get_soname = reinterpret_cast<get_soname_t>(
        linkerBase + reinterpret_cast<uintptr_t>(getSymbol(f, "__dl__ZNK6soinfo10get_sonameEv")));
    if (reinterpret_cast<uintptr_t>(get_soname) == linkerBase) {
      LOG_ERROR("Failed to get symbol get_soname");
      return false;
    }
    LOG_DEBUG("get_soname: {}", fmt::ptr(get_soname));
    get_primary_namespace = reinterpret_cast<get_primary_namespace_t>(
        linkerBase + reinterpret_cast<uintptr_t>(getSymbol(f, "__dl__ZN6soinfo21get_primary_namespaceEv")));
    if (reinterpret_cast<uintptr_t>(get_primary_namespace) == linkerBase) {
      LOG_ERROR("Failed to get symbol get_primary_namespace");
      return false;
    }
    LOG_DEBUG("get_primary_namespace: {}", fmt::ptr(get_primary_namespace));

    if (munmap(mapped, size) != 0) {
      LOG_ERROR("Failed to munmap {}: {}", path, std::strerror(errno));
    }
    if (close(fd) != 0) {
      LOG_ERROR("Failed to close fd for: {}: {}", path, std::strerror(errno));
    }

    for (auto&& [hdl, info] : *g_soinfo_handles_map) {
      auto const* soname = get_soname(info);
      if (soname && std::string(soname) == modloaderFile) {
        mainNamespace = get_primary_namespace(info);
        break;
      }
    }
    if (mainNamespace != nullptr) {
#ifdef __ANDROID__
      if (android_get_device_api_level() == 29) {
        android10Namespace = reinterpret_cast<Android10Namespace*>(mainNamespace);
        LOG_DEBUG("Android 10 modloader namespace: {}", fmt::ptr(android10Namespace));
        return true;
      }
#endif
      mprotect(reinterpret_cast<void*>(PAGE_START(reinterpret_cast<uintptr_t>(mainNamespace))), kPageSize,
               PROT_READ | PROT_WRITE);
      mainNamespace->set_isolated(false);
    } else {
      LOG_ERROR("Failed to get modloader namespace");
      return false;
    }
    LOG_DEBUG("modloader namespace: {} {}", mainNamespace->get_name(), fmt::ptr(mainNamespace));
  }
  return true;
}

bool add_ld_library_paths(std::vector<std::string>&& paths) {
  if (mainNamespace == nullptr) {
    return false;
  }
#ifdef __ANDROID__
  if (android10Namespace) {
    // Bionic can make the namespace read-only again after dlopen.
    auto* page = reinterpret_cast<void*>(PAGE_START(reinterpret_cast<uintptr_t>(android10Namespace)));
    if (mprotect(page, kPageSize, PROT_READ | PROT_WRITE) != 0) return false;
    auto& current = android10Namespace->ld_library_paths;
    // Keep bionic's initial allocation out of the app's allocator.
    [[clang::no_destroy]] static const auto original = std::move(current);
    if (current.empty()) current = original;
    current.insert(current.end(), paths.begin(), paths.end());
    return true;
  }
#endif
  std::vector<std::string> ldPaths = mainNamespace->get_ld_library_paths();
  ldPaths.insert(ldPaths.end(), paths.begin(), paths.end());
  mainNamespace->set_ld_library_paths(std::move(ldPaths));
  return true;
}

}  // namespace runtime_restriction
