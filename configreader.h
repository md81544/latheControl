#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace mgo {

class IConfigReader {
public:
    virtual std::string read(const std::string& key, const std::string& defaultValue = "") const
        = 0;
    virtual unsigned long readLong(const std::string& key, unsigned long defaultValue = 0) const
        = 0;
    virtual double readDouble(const std::string& key, double defaultValue = 0.0) const = 0;
    virtual bool readBool(const std::string& key, bool defaultValue) const = 0;
    // Changes a setting for the rest of this run (only: see updateConfigFile()
    // to change the file too)
    virtual void set(const std::string& key, const std::string& value) = 0;
    // The file the settings were read from, if any
    virtual std::string fileName() const { return {}; }
    virtual ~IConfigReader() = default;
};

// The text of a config file with key's value changed to value, leaving every
// other line as it was (its comments are the machine's history). The key is
// matched as ConfigReader does (case ignored), and must be set on exactly one
// line, not commented out. If comment isn't empty, it goes on a line of its
// own just above, as "# key: comment", replacing one left there by an earlier
// change. Nothing (and why, in error) if it can't be done
std::optional<std::string> replaceConfigValue(
    std::string_view text,
    std::string_view key,
    std::string_view value,
    std::string_view comment,
    std::string& error);

// Changes key's value in the config file at path (as replaceConfigValue()),
// keeping the old file as path + ".bak". The new file is written alongside
// and renamed over the old, so a power cut part way through leaves one or
// the other whole. Returns why not, if it couldn't
std::optional<std::string> updateConfigFile(
    const std::string& path,
    std::string_view key,
    std::string_view value,
    std::string_view comment);

// Note, default parameters are statically bound, but I'm leaving them
// all on the derived classes for reference. They should never need to change.

class MockConfigReader final : public IConfigReader {
    std::string read(const std::string&, const std::string& defaultValue = "") const override
    {
        return defaultValue;
    }
    unsigned long readLong(const std::string&, unsigned long defaultValue = 0) const override
    {
        return defaultValue;
    }
    double readDouble(const std::string&, double defaultValue = 0.0) const override
    {
        return defaultValue;
    }
    bool readBool(const std::string&, bool defaultValue) const override
    {
        return defaultValue;
    }
    void set(const std::string&, const std::string&) override { }
};

class ConfigReader final : public IConfigReader {
public:
    ConfigReader(const std::string& sConfigFileName);
    ~ConfigReader() { }
    std::string read(const std::string& key, const std::string& defaultValue = "") const override;
    unsigned long readLong(const std::string& key, unsigned long defaultValue = 0) const override;
    double readDouble(const std::string& key, double defaultValue = 0.0) const override;
    bool readBool(const std::string& key, bool defaultValue) const override;
    void set(const std::string& key, const std::string& value) override;
    std::string fileName() const override { return m_fileName; }

private:
    std::string m_fileName;
    std::unordered_map<std::string, std::string> m_map;
    // Lazy caches for bool, double, and long types.
    // We could use a map of variants, but as we only
    // support three types, it's simple enough like this.
    mutable std::unordered_map<std::string, bool> m_mapBool;
    mutable std::unordered_map<std::string, double> m_mapDouble;
    mutable std::unordered_map<std::string, long> m_mapLong;
};

} // namespace mgo
