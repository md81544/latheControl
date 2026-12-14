#include "configreader.h"

#include "safefile.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace {

void ltrim(std::string& s)
{
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), [](int ch) { return !std::isspace(ch); }));
}

void rtrim(std::string& s)
{
    s.erase(
        std::find_if(s.rbegin(), s.rend(), [](int ch) { return !std::isspace(ch); }).base(),
        s.end());
}

void trim(std::string& s)
{
    ltrim(s);
    rtrim(s);
}

std::string upper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), ::toupper);
    return s;
}

// The key a config line sets (upper case, as ConfigReader keeps them), or
// nothing for a blank line or a comment
std::optional<std::string> keyOf(std::string line)
{
    trim(line);
    if (line.empty() || line[0] == '#') {
        return std::nullopt;
    }
    const auto equals = line.find('=');
    if (equals == std::string::npos) {
        return std::nullopt;
    }
    std::string key = line.substr(0, equals);
    trim(key);
    return upper(key);
}

} // end anonymous namespace

namespace mgo {

std::optional<std::string> replaceConfigValue(
    std::string_view text,
    std::string_view key,
    std::string_view value,
    std::string_view comment,
    std::string& error)
{
    // Each line with its ending (if any), so the file is put back as it was
    std::vector<std::string> lines;
    for (std::size_t start = 0; start < text.size();) {
        const auto end = text.find('\n', start);
        const auto next = end == std::string_view::npos ? text.size() : end + 1;
        lines.emplace_back(text.substr(start, next - start));
        start = next;
    }
    const std::string wanted = upper(std::string(key));
    std::optional<std::size_t> found;
    for (std::size_t n = 0; n < lines.size(); ++n) {
        if (keyOf(lines[n]) == wanted) {
            if (found) {
                error = std::string(key) + " is set more than once";
                return std::nullopt;
            }
            found = n;
        }
    }
    if (!found) {
        error = std::string(key) + " isn't set in it";
        return std::nullopt;
    }
    std::string& line = lines[*found];
    // Keep the line up to the value (its spacing), and its ending
    const auto equals = line.find('=');
    const auto valueStart = line.find_first_not_of(" \t", equals + 1);
    const auto contentEnd = line.find_last_not_of("\r\n");
    const std::string ending = contentEnd == std::string::npos ? "" : line.substr(contentEnd + 1);
    std::string prefix = line.substr(0, equals + 1);
    if (valueStart != std::string::npos && valueStart <= contentEnd) {
        prefix = line.substr(0, valueStart);
    } else {
        prefix += " ";
    }
    // (A last line without an ending gets one, if a comment goes above it)
    const std::string lineEnding = ending.empty() ? "\n" : ending;
    line = prefix + std::string(value) + ending;
    if (!comment.empty()) {
        const std::string commentStart = "# " + std::string(key) + ":";
        const std::string commentLine = commentStart + " " + std::string(comment) + lineEnding;
        if (*found > 0) {
            std::string above = lines[*found - 1];
            ltrim(above);
            if (above.starts_with(commentStart)) {
                lines[*found - 1] = commentLine;
                found.reset();
            }
        }
        if (found) {
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(*found), commentLine);
        }
    }
    std::string result;
    for (const auto& l : lines) {
        result += l;
    }
    return result;
}

std::optional<std::string> updateConfigFile(
    const std::string& path,
    std::string_view key,
    std::string_view value,
    std::string_view comment)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    // (If it's a link, the file it links to is changed)
    const fs::path target = fs::canonical(path, ec);
    if (ec) {
        return "Couldn't find " + path + ": " + ec.message();
    }
    std::string text;
    {
        std::ifstream in(target, std::ios::binary);
        if (!in) {
            return "Couldn't read " + target.string();
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        text = ss.str();
    }
    std::string why;
    const auto changed = replaceConfigValue(text, key, value, comment, why);
    if (!changed) {
        return "Couldn't change " + target.string() + ": " + why;
    }
    if (auto failed = writeFileSafely(target.string(), *changed); !failed.empty()) {
        return failed;
    }
    return std::nullopt;
}

ConfigReader::ConfigReader(const std::string& cfgfile)
    : m_fileName(cfgfile)
{
    // Open the config file
    std::ifstream ifs;
    ifs.open(cfgfile.c_str(), std::ios::in);
    if (!ifs) {
        throw std::runtime_error("Could not open " + cfgfile);
    }
    std::string line;
    size_t n;
    while (getline(ifs, line)) {
        trim(line);
        if (line != "" && line[0] != '#') {
            n = line.find("=");
            if (n > 0) {
                std::string key = line.substr(0, n);
                trim(key);
                std::transform(key.begin(), key.end(), key.begin(), ::toupper);
                std::string value = line.substr(n + 1);
                trim(value);
                m_map[key] = value;
            }
        }
    }
    ifs.close();
}

void ConfigReader::set(const std::string& key, const std::string& value)
{
    std::string upperKey = key;
    trim(upperKey);
    m_map[upper(upperKey)] = value;
    // (The caches are kept by the key as each reader spelt it)
    m_mapBool.clear();
    m_mapDouble.clear();
    m_mapLong.clear();
}

std::string ConfigReader::read(const std::string& key, const std::string& defaultValue) const
{
    std::string upperKey = key;
    std::string value;
    trim(upperKey);
    std::transform(upperKey.begin(), upperKey.end(), upperKey.begin(), ::toupper);
    auto it = m_map.find(upperKey);
    if (it == m_map.end()) {
        value = defaultValue;
    } else {
        value = it->second;
        if (value.empty()) {
            value = defaultValue;
        }
    }
    // Finally - if the value contains the string ${...} then we
    // should substitute its contents for another variable from the
    // config file.
    size_t pos;
    while ((pos = value.find("${")) != std::string::npos) {
        size_t endPos = value.find("}", pos);
        if (endPos == std::string::npos) {
            break; // no terminating brace so return string as is
        }
        std::string key = value.substr(pos + 2, (endPos - pos) - 2);
        value = value.substr(0, pos) + read(key, "") + value.substr(endPos + 1);
    }
    return value;
}

unsigned long ConfigReader::readLong(const std::string& key, unsigned long defaultValue) const
{
    auto it = m_mapLong.find(key);
    if (it != m_mapLong.end()) {
        return it->second;
    }
    long rc = std::stoul(read(key, std::to_string(defaultValue)));
    m_mapLong.insert({ key, rc });
    return rc;
}

double ConfigReader::readDouble(const std::string& key, double defaultValue) const
{
    auto it = m_mapDouble.find(key);
    if (it != m_mapDouble.end()) {
        return it->second;
    }
    double rc = std::stod(read(key, std::to_string(defaultValue)));
    m_mapDouble.insert({ key, rc });
    return rc;
}

bool ConfigReader::readBool(const std::string& key, bool defaultBoolValue) const
{
    auto it = m_mapBool.find(key);
    if (it != m_mapBool.end()) {
        return it->second;
    }
    std::string defaultValue;
    if (defaultBoolValue == true) {
        defaultValue = "Y";
    } else {
        defaultValue = "N";
    }
    std::string value = read(key, defaultValue);
    std::transform(value.begin(), value.end(), value.begin(), ::toupper);
    bool rc;
    if (value[0] == 'Y' || value[0] == 'T') {
        rc = true;
    } else {
        rc = false;
    }
    m_mapBool.insert({ key, rc });
    return rc;
}

} // namespace mgo
