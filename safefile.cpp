#include "safefile.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <unistd.h>

namespace mgo {

std::string writeFileSafely(const std::string& path, const std::string& text)
{
    namespace fs = std::filesystem;
    const std::string temporary = path + ".new";
    const auto failed = [&temporary](const std::string& what) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return what;
    };
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return "Couldn't write " + temporary + ": " + std::strerror(errno);
    }
    std::size_t written = 0;
    while (written < text.size()) {
        const ssize_t n = ::write(fd, text.data() + written, text.size() - written);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            const std::string why = std::strerror(errno);
            ::close(fd);
            return failed("Couldn't write " + temporary + ": " + why);
        }
        written += static_cast<std::size_t>(n);
    }
    // (On to the SD card before the rename, so the new name never refers to a
    // file whose contents haven't been written yet)
    const bool synced = ::fsync(fd) == 0;
    const std::string syncError = synced ? "" : std::strerror(errno);
    if (::close(fd) != 0 || !synced) {
        return failed(
            "Couldn't write " + temporary + ": " + (synced ? std::strerror(errno) : syncError));
    }
    std::error_code ec;
    if (fs::exists(path, ec)) {
        // (Keeping its permissions, e.g. if it's only readable by its owner)
        fs::permissions(temporary, fs::status(path, ec).permissions(), ec);
        fs::copy_file(path, path + ".bak", fs::copy_options::overwrite_existing, ec);
        if (ec) {
            return failed("Couldn't keep " + path + " as " + path + ".bak: " + ec.message());
        }
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        return failed("Couldn't replace " + path + ": " + ec.message());
    }
    // And the rename itself
    const std::string dir = fs::path(path).parent_path().empty()
        ? std::string(".")
        : fs::path(path).parent_path().string();
    if (const int d = ::open(dir.c_str(), O_RDONLY); d >= 0) {
        ::fsync(d);
        ::close(d);
    }
    return "";
}

} // namespace mgo
