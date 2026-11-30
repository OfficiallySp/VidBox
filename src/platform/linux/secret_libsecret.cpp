// common.h's password store on Linux: the desktop's Secret Service (GNOME Keyring, KWallet) through libsecret.
//
// libsecret is loaded at run time, so VidBox still starts where it is missing (then the password just isn't
// remembered). The settings file keeps only "secret:<id>"; the password itself lives in the keyring.
#include "common.h"

#ifdef VIDBOX_HAVE_LIBSECRET

#include <libsecret/secret.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <mutex>

namespace {

const SecretSchema kSchema = {
    "app.vidbox.KvmPassword",
    SECRET_SCHEMA_NONE,
    {{"id", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
    0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

struct Api {
  decltype(&secret_password_store_sync) store = nullptr;
  decltype(&secret_password_lookup_sync) lookup = nullptr;
  decltype(&secret_password_free) free = nullptr;
  void (*errorFree)(GError*) = nullptr;
};

const Api* Load() {
  static Api api;
  static bool ok = [] {
    void* h = dlopen("libsecret-1.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
      LogF("secret: libsecret not available (%s); passwords won't be remembered", dlerror());
      return false;
    }
    api.store = reinterpret_cast<decltype(api.store)>(dlsym(h, "secret_password_store_sync"));
    api.lookup = reinterpret_cast<decltype(api.lookup)>(dlsym(h, "secret_password_lookup_sync"));
    api.free = reinterpret_cast<decltype(api.free)>(dlsym(h, "secret_password_free"));
    api.errorFree = reinterpret_cast<void (*)(GError*)>(dlsym(RTLD_DEFAULT, "g_error_free"));
    if (!api.errorFree) {
      if (void* g = dlopen("libglib-2.0.so.0", RTLD_NOW | RTLD_LOCAL))
        api.errorFree = reinterpret_cast<void (*)(GError*)>(dlsym(g, "g_error_free"));
    }
    return api.store && api.lookup && api.free;
  }();
  return ok ? &api : nullptr;
}

void LogError(const Api* api, const char* what, GError* e) {
  if (!e) return;
  LogF("secret: %s failed: %s", what, e->message ? e->message : "?");
  if (api->errorFree) api->errorFree(e);
}

std::string RandomId() {
  unsigned char b[16] = {};
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    ssize_t n = read(fd, b, sizeof(b));
    (void)n;
    close(fd);
  }
  char hex[33];
  for (int i = 0; i < 16; ++i) snprintf(hex + i * 2, 3, "%02x", b[i]);
  return hex;
}

}  // namespace

bool CanProtectStrings() { return Load() != nullptr; }

std::string ProtectString(const std::string& plain) {
  const Api* api = Load();
  if (!api) return {};
  std::string id = RandomId();
  GError* err = nullptr;
  gboolean ok = api->store(&kSchema, SECRET_COLLECTION_DEFAULT, "VidBox KVM password", plain.c_str(), nullptr, &err,
                           "id", id.c_str(), nullptr);
  if (!ok) {
    LogError(api, "store", err);
    return {};
  }
  return "secret:" + id;
}

std::string UnprotectString(const std::string& stored) {
  if (stored.rfind("secret:", 0) != 0) return {};  // a Windows DPAPI blob copied over, or empty
  const Api* api = Load();
  if (!api) return {};
  GError* err = nullptr;
  gchar* pw = api->lookup(&kSchema, nullptr, &err, "id", stored.c_str() + 7, nullptr);
  if (!pw) {
    LogError(api, "lookup", err);
    return {};
  }
  std::string r = pw;
  api->free(pw);
  return r;
}

#else  // built without libsecret's headers

bool CanProtectStrings() { return false; }
std::string ProtectString(const std::string&) { return {}; }
std::string UnprotectString(const std::string&) { return {}; }

#endif
