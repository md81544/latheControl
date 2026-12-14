#pragma once

#include <string>

namespace mgo {

// Replaces the file at path with text, so that a power cut part way through
// leaves either the old file or the new one whole (on the Pi's SD card): text
// goes to path.new, on to the disk, and is then renamed over path. The file
// it replaces (if any) is kept as path.bak. Returns why it couldn't, or empty
std::string writeFileSafely(const std::string& path, const std::string& text);

} // namespace mgo
