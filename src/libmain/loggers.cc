#include "nix/main/loggers.hh"
#include "nix/main/common-args.hh"
#include "nix/util/environment-variables.hh"
#include "nix/main/progress-bar.hh"
#include "nix/util/config-global.hh"

namespace nix {

static LogFormat parseLogFormat(const std::string & logFormatStr)
{
    if (logFormatStr == "raw")
        return LogFormat::raw;
    else if (logFormatStr == "raw-with-logs")
        return LogFormat::rawWithLogs;
    else if (logFormatStr == "internal-json")
        return LogFormat::internalJSON;
    else if (logFormatStr == "bar")
        return LogFormat::bar;
    else if (logFormatStr == "bar-with-logs")
        return LogFormat::barWithLogs;
    else if (logFormatStr == "tui")
        return LogFormat::tui;
    else if (logFormatStr == "tui-tree")
        return LogFormat::tuiTree;
    throw UsageError("option 'log-format' has an invalid value '%s'", logFormatStr);
}

std::optional<std::string> LogFormatSetting::parse(const std::string & str) const
{
    if (str.empty())
        return std::nullopt;
    parseLogFormat(str);
    return str;
}

void LogFormatSetting::convertToArg(Args & args, const std::string & category)
{
    args.addFlag({
        .longName = name,
        .description =
            "Set the format of log output; one of `raw`, `raw-with-logs`, `internal-json`, `bar`, `bar-with-logs`, `tui` or `tui-tree`.",
        .category = loggingCategory,
        .labels = {"format"},
        .handler = {[this](std::string s) {
            parseLogFormat(s);
            override(s);
        }},
    });
}

LogFormatSettings logFormatSettings;

static GlobalConfig::Register rLogFormatSettings(&logFormatSettings);

static std::unique_ptr<Logger> makeLogger(LogFormat format)
{
    switch (format) {
    case LogFormat::raw:
        return makeSimpleLogger(false);
    case LogFormat::rawWithLogs:
        return makeSimpleLogger(true);
    case LogFormat::internalJSON:
        return makeJSONLogger(getStandardError());
    case LogFormat::bar:
        return makeProgressBar();
    case LogFormat::barWithLogs: {
        auto logger = makeProgressBar();
        logger->setPrintBuildLogs(true);
        return logger;
    }
    case LogFormat::tui:
        return makeProgressIndicator();
    case LogFormat::tuiTree:
        return makeTreeProgressIndicator();
    default:
        unreachable();
    }
}

void setLogFormat(const std::string & logFormatStr)
{
    setLogFormat(parseLogFormat(logFormatStr));
}

void setLogFormat(const LogFormat & logFormat)
{
    auto format = getEnv("NIX_GET_COMPLETIONS") ? LogFormat::raw : logFormat;
    logger->stop();
    logger = makeLogger(format).release();
}

} // namespace nix
