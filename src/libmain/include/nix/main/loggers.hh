#pragma once
///@file

#include "nix/util/configuration.hh"
#include "nix/util/types.hh"

namespace nix {

enum class LogFormat {
    raw,
    rawWithLogs,
    internalJSON,
    bar,
    barWithLogs,
    tui,
    tuiTree,
};

struct LogFormatSetting : public BaseSetting<std::optional<std::string>>
{
    LogFormatSetting(
        Config * options,
        const std::optional<std::string> & def,
        const std::string & name,
        const std::string & description,
        const StringSet & aliases = {})
        : BaseSetting<std::optional<std::string>>(def, true, name, description, aliases)
    {
        options->addSetting(this);
    }

    std::optional<std::string> parse(const std::string & str) const override;
    void convertToArg(Args & args, const std::string & category) override;
};

struct LogFormatSettings : Config
{
    LogFormatSetting logFormat{
        this,
        std::nullopt,
        "log-format",
        R"(
          The format of log output; one of `raw`, `raw-with-logs`,
          `internal-json`, `bar`, `bar-with-logs`, `tui`, or `tui-tree`.
          If unset, defaults to `bar` for `nix` and `nix-prefetch-url`
          (or `raw-with-logs` for legacy commands).
        )"};
};

extern LogFormatSettings logFormatSettings;

void setLogFormat(const std::string & logFormatStr);
void setLogFormat(const LogFormat & logFormat);

} // namespace nix
