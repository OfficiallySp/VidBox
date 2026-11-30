// common.h's password store where there is none (the "unsupported" engine on Linux and macOS): the password is
// never written to disk, so "Remember password" only lasts for the session.
#include "common.h"

bool CanProtectStrings() { return false; }
std::string ProtectString(const std::string&) { return {}; }
std::string UnprotectString(const std::string&) { return {}; }
