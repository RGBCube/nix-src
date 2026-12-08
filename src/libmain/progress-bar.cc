#include "nix/main/progress-bar.hh"
#include "nix/util/terminal.hh"
#include "nix/util/sync.hh"
#include "nix/util/signals.hh"
#include "nix/store/path.hh"
#include "nix/util/file-system.hh"
#include "nix/store/names.hh"
#include "nix/store/store-api.hh"
#include "nix/store/derivations.hh"
#include "nix/store/active-builds.hh"
#include "nix/util/util.hh"

#include <nlohmann/json.hpp>

#include <deque>
#include <functional>
#include <map>
#include <span>
#include <thread>
#include <sstream>
#include <iostream>
#include <chrono>
#include <unordered_map>
#include <unordered_set>

#ifndef _WIN32
#  include <poll.h>
#  include <termios.h>
#  include <unistd.h>
#endif

namespace nix {

namespace {

static std::string_view getS(const std::vector<Logger::Field> & fields, size_t n)
{
    if (n < fields.size()) {
        if (auto p = std::get_if<std::string>(&fields[n].raw))
            return *p;
    }
    throw Error("could not get expected log field of type 'string' at index %d", n);
}

static uint64_t getI(const std::vector<Logger::Field> & fields, size_t n)
{
    if (n < fields.size()) {
        if (auto p = std::get_if<uint64_t>(&fields[n].raw))
            return *p;
    }
    throw Error("could not get expected log field of type 'int' at index %d", n);
}

static std::string_view storePathToName(std::string_view path)
{
    auto base = baseNameOf(path);
    auto i = base.find('-');
    return i == std::string::npos ? base.substr(0, 0) : base.substr(i + 1);
}

static std::string_view storePathToNameWithoutDrvSuffix(std::string_view path)
{
    auto res = storePathToName(path);
    if (hasSuffix(res, drvExtension))
        res.remove_suffix(drvExtension.size());
    return res;
}

/**
 * Progress of a garbage collection, as reported by the `nix.gc.*`
 * fields of field-only results on the `CollectGarbage` activity.
 */
struct GCStatus
{
    bool dryRun = false;
    bool haveProgress = false;
    uint64_t alive = 0, deleted = 0, bytesFreed = 0;
};

/**
 * The store that the progress indicator queries for active builds.
 * Note: this object intentionally leaks to avoid destructor ordering
 * issues with the progress indicator's threads.
 */
static auto * const progressBarStore = new Sync<std::weak_ptr<Store>>();

/**
 * Pending `queryMissing()` results reported before a build begins,
 * consumed by tree-based progress indicators to populate the queued
 * dependency graph upfront. Intentionally leaked like `progressBarStore`.
 */
struct PendingMissing
{
    std::weak_ptr<Store> store;
    std::vector<std::string> willBuild;
    std::vector<std::string> willSubstitute;
    uint64_t expectedSubstitutes = 0;
    std::function<void()> onNotify;
};

static auto * const progressBarMissing = new Sync<PendingMissing>();

/**
 * Base class for loggers that keep track of the running activities
 * and display their progress in a "frame" of one or more lines at the
 * bottom of the terminal. Log messages are printed above the frame.
 * Subclasses only need to implement `renderFrame()`.
 *
 * Subclasses must call `start()` after construction, and `stop()` in
 * their destructor (since the update thread calls `renderFrame()`).
 */
class ProgressBarBase : public Logger
{
protected:
    struct ActInfo
    {
        std::string s, lastLine, phase;
        ActivityType type = actUnknown;
        uint64_t done = 0;
        uint64_t expected = 0;
        uint64_t running = 0;
        uint64_t failed = 0;
        std::map<ActivityType, uint64_t> expectedByType;
        bool visible = true;
        ActivityId parent;
        std::optional<std::string> name;
        std::chrono::time_point<std::chrono::steady_clock> startTime;
        bool logged = false;
        /**
         * For `actStringly` activities, the structured activity name
         * (e.g. `"LockFlake"`, `"EvaluateFlakeDerivationOutput"`, `"CollectGarbage"`).
         */
        std::string activityName;

        /**
         * Set for `CollectGarbage` activities.
         */
        std::optional<GCStatus> gc;

        /**
         * For `actBuild`, `actPostBuildHook`, and `actBuildWaiting`
         * activities, the derivation path (and remote machine for builds).
         */
        std::optional<std::string> drvPath;
        std::string machineName;

        /**
         * For `actSubstitute`, `actQueryPathInfo`, and `actCopyPath`
         * activities, the store path and source/destination store URIs.
         */
        std::optional<std::string> storePath;
        std::string substituter;
        std::string srcStore;
        std::string dstStore;
        bool actFailed = false;
        bool hasGraph = false;
    };

    struct ActivitiesByType
    {
        std::map<ActivityId, std::list<ActInfo>::iterator> its;
        uint64_t done = 0;
        uint64_t expected = 0;
        uint64_t failed = 0;
    };

    struct State
    {
        std::list<ActInfo> activities;
        std::map<ActivityId, std::list<ActInfo>::iterator> its;

        std::map<ActivityType, ActivitiesByType> activitiesByType;

        uint64_t filesLinked = 0, bytesLinked = 0;

        uint64_t corruptedPaths = 0, untrustedPaths = 0;

        bool active = true;
        size_t suspensions = 0;
        bool haveUpdate = true;

        bool isPaused() const
        {
            return suspensions > 0;
        }
    };

    /**
     * What we last wrote to the terminal.
     */
    struct Screen
    {
        /**
         * The frame last written, used to avoid unnecessary redraws
         * (see `redraw()`). `std::nullopt` forces a redraw.
         */
        std::optional<std::string> lastFrame;

        /**
         * The number of lines of the frame currently on the
         * terminal. The cursor is on the last of these lines.
         */
        size_t linesShown = 0;

        /**
         * Whether we're on the alternate screen (see
         * `enterAltScreen()`).
         */
        bool altScreen = false;

        struct DeferredOutput
        {
            bool toStdout;
            std::string data;
        };

        /**
         * Output written while on the alternate screen, to be written
         * to the normal screen when we leave the alternate screen.
         */
        std::vector<DeferredOutput> deferredOutput;

        /**
         * The most recent lines of log output written while on the
         * alternate screen.
         */
        std::deque<std::string> recentLog;
    };

    /**
     * The maximum number of lines kept in `Screen::recentLog`.
     */
    static constexpr size_t maxRecentLog = 500;

    Sync<Screen> screen_;

    Sync<State> state_;

    std::thread updateThread;

    std::condition_variable quitCV, updateCV;

    std::atomic<bool> printBuildLogs = false;
    bool isTTY;

    std::unique_ptr<InterruptCallback> interruptCallback, stopCallback, contCallback, winchCallback;

    void hideCursorIfNeeded() const
    {
        if (isTTY)
            writeToStderr("\e[?25l");
    }

    void unhideCursorIfNeeded() const
    {
        if (isTTY)
            writeToStderr("\e[?7h\e[?25h");
    }

    ProgressBarBase(bool isTTY)
        : isTTY(isTTY)
    {
        state_.lock()->active = isTTY;
    }

    /**
     * Render the frame to be displayed, one string per line. Lines
     * are truncated to the terminal width by the caller. Set
     * `nextWakeup` to request a redraw after some time, even if
     * there are no activity updates.
     */
    virtual std::vector<std::string>
    renderFrame(State & state, std::chrono::steady_clock::time_point now, std::chrono::milliseconds & nextWakeup) = 0;

    /**
     * Hook for subclasses that read keyboard input: stop reading from
     * the terminal and restore its settings, because something else
     * (e.g. the REPL, a prompt, or the shell after Ctrl-Z) needs it.
     * Called with the state lock held.
     */
    virtual void suspendInput(State & state) {}

    /**
     * Undo `suspendInput()`. Called with the state lock held, if the
     * progress bar is active and not paused.
     */
    virtual void resumeInput(State & state) {}

    /**
     * Hooks for subclasses that track the build/substitution dependency graph.
     * Called with the state lock held.
     */
    virtual void onActivityStarted(State & state, const ActInfo & act) {}
    virtual void onActivityStopped(State & state, ActivityId id, const ActInfo & act) {}
    virtual void onCopyPathsGraph(
        ActivityId actId, const std::string & srcStore, const std::string & dstStore, const nlohmann::json & refs)
    {
    }

public:

    /**
     * Start the update thread and register signal callbacks. This
     * can't be done in the constructor since the update thread calls
     * `renderFrame()`.
     */
    void start()
    {
        hideCursorIfNeeded();

        interruptCallback = createInterruptCallback([&]() {
            /* Don't print the current activities, since we're about
               to abort them anyway. */
            pause(false);
            redraw({"shutting down"});
        });

        /* On Ctrl-Z, unhide the cursor and give the terminal back
           before the process is stopped. */
        stopCallback = createSignalCallback(SignalType::Stop, [&]() {
            auto state(state_.lock());
            if (state->active && !state->isPaused()) {
                suspendInput(*state);
                unhideCursorIfNeeded();
            }
        });

        /* Redraw the progress bar when the process is resumed or the
           terminal size changes. */
        auto redrawCallback = [&](bool resumed) {
            auto state(state_.lock());
            if (state->active && !state->isPaused()) {
                if (resumed) {
                    /* The shell has printed stuff since we were
                       stopped, so don't overwrite it. */
                    screen_.lock()->linesShown = 0;
                    resumeInput(*state);
                }
                /* Force a redraw, since the new output may be
                   identical to the one cached by redraw(). */
                invalidateRedrawCache();
                hideCursorIfNeeded();
                update(*state);
            }
        };
        contCallback = createSignalCallback(SignalType::Cont, [=]() { redrawCallback(true); });
        winchCallback = createSignalCallback(SignalType::Winch, [=]() { redrawCallback(false); });

        updateThread = std::thread([&]() {
            auto state(state_.lock());
            auto nextWakeup = std::chrono::milliseconds::max();
            while (state->active) {
                if (!state->haveUpdate)
                    state.wait_for(updateCV, nextWakeup);
                nextWakeup = draw(*state);
                state.wait_for(quitCV, std::chrono::milliseconds(50));
            }
        });
    }

    ~ProgressBarBase()
    {
        stop();
    }

    /* Called by destructor, can't be overridden */
    void stop() override final
    {
        {
            auto state(state_.lock());
            if (state->active) {
                suspendInput(*state);
                state->active = false;
                clearProgressDisplay();
                unhideCursorIfNeeded();
                updateCV.notify_one();
                quitCV.notify_one();
            }
        }
        if (updateThread.joinable())
            updateThread.join();
    }

    void pause() override
    {
        pause(true);
    }

    void pause(bool showActivities)
    {
        auto state(state_.lock());
        state->suspensions++;
        if (state->suspensions > 1) {
            // already paused
            return;
        }

        if (state->active) {
            suspendInput(*state);
            clearProgressDisplay();
            /* Show activities that were previously only shown on the
               progress bar. Otherwise the user won't know what's
               happening. */
            if (showActivities)
                for (auto & act : state->activities)
                    logActivity(*state, lvlNotice, act);
            unhideCursorIfNeeded();
        }
    }

    void resume() override
    {
        auto state(state_.lock());
        if (state->suspensions == 0) {
            log(*state,
                lvlError,
                "nix::ProgressBar: resume() called without a matching preceding pause(). This is a bug.");
            return;
        } else {
            state->suspensions--;
        }
        if (state->suspensions == 0) {
            if (state->active) {
                clearProgressDisplay();
                hideCursorIfNeeded();
                resumeInput(*state);
            }
            state->haveUpdate = true;
            updateCV.notify_one();
        }
    }

    bool isVerbose() override
    {
        return printBuildLogs;
    }

    void log(Verbosity lvl, std::string_view s) noexcept override
    {
        if (lvl > verbosity)
            return;
        auto state(state_.lock());
        log(*state, lvl, s);
    }

    void logEI(const ErrorInfo & ei) noexcept override
    {
        auto state(state_.lock());

        std::ostringstream oss;
        showErrorInfo(oss, ei, loggerSettings.showTrace.get());

        log(*state, ei.level, oss.view());
    }

    void log(State & state, Verbosity lvl, std::string_view s) noexcept
    {
        if (state.active) {
            clearProgressDisplay(filterANSIEscapes(s, !isTTY) + ANSI_NORMAL "\n");
            draw(state);
        } else {
            writeToStderr(filterANSIEscapes(s, !isTTY) + "\n");
        }
    }

    virtual void logActivity(State & state, Verbosity lvl, ActInfo & act) noexcept
    {
        if (!act.logged && lvl <= verbosity && !act.s.empty() && act.type != actBuildWaiting) {
            log(state, lvl, act.s + "...");
            act.logged = true;
        }
    }

    std::list<ActInfo>::iterator addActivity(
        State & state, ActivityId act, Verbosity lvl, ActivityType type, std::string s, ActivityId parent) noexcept
    {
        state.activities.emplace_back(
            ActInfo{.s = std::move(s), .type = type, .parent = parent, .startTime = std::chrono::steady_clock::now()});
        auto i = std::prev(state.activities.end());
        state.its.emplace(act, i);
        state.activitiesByType[type].its.emplace(act, i);

        logActivity(state, lvl, *i);

        return i;
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        ActivityType type,
        const std::string & s,
        const Fields & fields,
        ActivityId parent) noexcept override
    {
        auto state(state_.lock());

        auto i = addActivity(*state, act, lvl, type, s, parent);

        if (type == actBuild) {
            auto name = storePathToNameWithoutDrvSuffix(getS(fields, 0));
            i->s = fmt("building " ANSI_BOLD "%s" ANSI_NORMAL, name);
            auto machineName = getS(fields, 1);
            if (machineName != "")
                i->s += fmt(" on " ANSI_BOLD "%s" ANSI_NORMAL, machineName);
            i->name = DrvName(name).name;
            i->drvPath = getS(fields, 0);
            i->machineName = machineName;
        }

        if (type == actSubstitute) {
            auto path = std::string(getS(fields, 0));
            auto name = storePathToName(path);
            auto sub = std::string(getS(fields, 1));
            i->s =
                fmt(hasPrefix(sub, "local") ? "copying " ANSI_BOLD "%s" ANSI_NORMAL " from %s"
                                            : "fetching " ANSI_BOLD "%s" ANSI_NORMAL " from %s",
                    name,
                    sub);
            i->storePath = std::move(path);
            i->substituter = std::move(sub);
        }

        if (type == actPostBuildHook) {
            auto path = std::string(getS(fields, 0));
            auto name = storePathToNameWithoutDrvSuffix(path);
            i->s = fmt("post-build " ANSI_BOLD "%s" ANSI_NORMAL, name);
            i->name = DrvName(name).name;
            i->drvPath = std::move(path);
        }

        if (type == actBuildWaiting && !fields.empty()) {
            if (auto p = std::get_if<std::string>(&fields[0].raw))
                i->drvPath = *p;
        }

        if (type == actQueryPathInfo) {
            auto path = std::string(getS(fields, 0));
            auto name = storePathToName(path);
            auto sub = std::string(getS(fields, 1));
            i->s = fmt("querying " ANSI_BOLD "%s" ANSI_NORMAL " on %s", name, sub);
            i->storePath = std::move(path);
            i->substituter = std::move(sub);
        }

        if (type == actCopyPath) {
            if (fields.size() >= 1)
                if (auto p = std::get_if<std::string>(&fields[0].raw))
                    i->storePath = *p;
            if (fields.size() >= 2)
                if (auto p = std::get_if<std::string>(&fields[1].raw))
                    i->srcStore = *p;
            if (fields.size() >= 3)
                if (auto p = std::get_if<std::string>(&fields[2].raw))
                    i->dstStore = *p;
        }

        if ((type == actFileTransfer && hasAncestor(*state, actCopyPath, parent))
            || (type == actFileTransfer && hasAncestor(*state, actQueryPathInfo, parent))
            || (type == actCopyPath && hasAncestor(*state, actSubstitute, parent)))
            i->visible = false;

        onActivityStarted(*state, *i);
        update(*state);
    }

    void startActivity(
        ActivityId act,
        Verbosity lvl,
        std::string_view name,
        Metadata metadata,
        std::string_view s,
        ActivityId parent) noexcept override
    {
        auto state(state_.lock());

        auto i = addActivity(*state, act, lvl, actStringly, std::string(s), parent);
        i->activityName = std::string(name);

        if (name == "CollectGarbage") {
            i->gc.emplace();
            for (auto & [key, value] : metadata)
                if (key == "nix.gc.dry_run")
                    if (auto p = std::get_if<uint64_t>(&value.raw))
                        i->gc->dryRun = *p != 0;
        }

        update(*state);
    }

    /* Return the closest ancestor activity with the specified type, or
       nullptr if none exists. */
    static const ActInfo * findAncestor(State & state, ActivityType type, ActivityId act)
    {
        while (act != 0) {
            auto i = state.its.find(act);
            if (i == state.its.end())
                break;
            if (i->second->type == type)
                return &*i->second;
            act = i->second->parent;
        }
        return nullptr;
    }

    /* Check whether an activity has an ancestor with the specified
       type. */
    static bool hasAncestor(State & state, ActivityType type, ActivityId act)
    {
        return findAncestor(state, type, act) != nullptr;
    }

    void stopActivity(ActivityId act) noexcept override
    {
        auto state(state_.lock());

        auto i = state->its.find(act);
        if (i != state->its.end()) {

            auto & actByType = state->activitiesByType[i->second->type];
            actByType.done += i->second->done;
            actByType.failed += i->second->failed;

            for (auto & j : i->second->expectedByType)
                state->activitiesByType[j.first].expected -= j.second;

            onActivityStopped(*state, act, *i->second);

            actByType.its.erase(act);
            state->activities.erase(i->second);
            state->its.erase(i);
        }

        update(*state);
    }

    void result(ActivityId act, ResultType type, const std::vector<Field> & fields) noexcept override
    {
        auto state(state_.lock());

        if (type == resFileLinked) {
            state->filesLinked++;
            state->bytesLinked += getI(fields, 0);
            update(*state);
        }

        else if (type == resBuildLogLine || type == resPostBuildLogLine) {
            auto lastLine = chomp(getS(fields, 0));
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo & info = *i->second;
            if (printBuildLogs) {
                auto suffix = "> ";
                if (type == resPostBuildLogLine) {
                    suffix = " (post)> ";
                }
                log(*state, lvlInfo, ANSI_FAINT + info.name.value_or("unnamed") + suffix + ANSI_NORMAL + lastLine);
            } else {
                /* Move this activity to the end of the list, making it
                   the most recent one. Note that splice() doesn't
                   invalidate iterators. */
                state->activities.splice(state->activities.end(), state->activities, i->second);
                info.lastLine = lastLine;
                update(*state);
            }
        }

        else if (type == resUntrustedPath) {
            state->untrustedPaths++;
            update(*state);
        }

        else if (type == resCorruptedPath) {
            state->corruptedPaths++;
            update(*state);
        }

        else if (type == resSetPhase) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            i->second->phase = getS(fields, 0);
            update(*state);
        }

        else if (type == resProgress) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo & actInfo = *i->second;
            actInfo.done = getI(fields, 0);
            actInfo.expected = getI(fields, 1);
            actInfo.running = getI(fields, 2);
            actInfo.failed = getI(fields, 3);
            update(*state);
        }

        else if (type == resSetExpected) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo & actInfo = *i->second;
            auto type = (ActivityType) getI(fields, 0);
            auto & j = actInfo.expectedByType[type];
            state->activitiesByType[type].expected -= j;
            j = getI(fields, 1);
            state->activitiesByType[type].expected += j;
            update(*state);
        }

        else if (type == resFetchStatus) {
            auto i = state->its.find(act);
            assert(i != state->its.end());
            ActInfo & actInfo = *i->second;
            actInfo.lastLine = getS(fields, 0);
            update(*state);
        }
    }

    void result(ActivityId act, Metadata fields) noexcept override
    {
        auto state(state_.lock());

        auto i = state->its.find(act);
        if (i == state->its.end())
            return;

        if (i->second->type == actBuild || i->second->type == actSubstitute || i->second->type == actCopyPath) {
            for (auto & [key, value] : fields) {
                if (key == "error.type")
                    i->second->actFailed = true;
                else if (i->second->type == actBuild && key == "nix.build.result") {
                    if (auto p = std::get_if<const nlohmann::json *>(&value.raw);
                        p && *p && (*p)->is_object() && (*p)->contains("success")
                        && (*p)->at("success").is_boolean() && !(*p)->at("success").get<bool>())
                        i->second->actFailed = true;
                }
            }
        }

        if (i->second->type == actCopyPaths && !hasAncestor(*state, actBuild, i->second->parent)
            && !hasAncestor(*state, actSubstitute, i->second->parent)) {
            std::string srcStore, dstStore;
            const nlohmann::json * refs = nullptr;
            for (auto & [key, value] : fields) {
                if (key == "nix.copy.src") {
                    if (auto p = std::get_if<std::string>(&value.raw))
                        srcStore = *p;
                } else if (key == "nix.copy.dst") {
                    if (auto p = std::get_if<std::string>(&value.raw))
                        dstStore = *p;
                } else if (key == "nix.copy.references") {
                    if (auto p = std::get_if<const nlohmann::json *>(&value.raw); p && *p && (*p)->is_object())
                        refs = *p;
                }
            }
            if (refs) {
                i->second->hasGraph = true;
                onCopyPathsGraph(act, srcStore, dstStore, *refs);
                update(*state);
            }
        }

        if (auto & gc = i->second->gc) {
            for (auto & [key, value] : fields) {
                auto n = std::get_if<uint64_t>(&value.raw);
                if (!n)
                    continue;
                if (key == "nix.gc.alive_paths")
                    gc->alive = *n;
                else if (key == "nix.gc.deleted_paths" || key == "nix.gc.dead_paths")
                    gc->deleted = *n;
                else if (key == "nix.gc.freed_bytes")
                    gc->bytesFreed = *n;
            }
            gc->haveProgress = true;
            update(*state);
        }
    }

    void update(State & state) noexcept
    {
        state.haveUpdate = true;
        updateCV.notify_one();
    }

    /**
     * Replace the frame currently on the terminal by `lines`, if it
     * has changed.
     *
     * Excessive redrawing is noticeable on slow terminals, and it interferes
     * with text selection in some terminals, including libvte-based terminal
     * emulators.
     */
    void redraw(const std::vector<std::string> & lines) noexcept
    {
        std::string frame;
        for (const auto & [n, line] : enumerate(lines)) {
            if (n)
                frame += "\n";
            /* Reset attributes and erase the rest of the line. */
            frame += line + ANSI_NORMAL "\e[K";
        }

        auto screen(screen_.lock());
        if (frame == screen->lastFrame)
            return;

        /* On the alternate screen, we own the entire screen, so we can
           draw from the top-left corner (`\e[H`). */
        auto s = (screen->altScreen ? "\e[H" : cursorToFrameStart(screen->linesShown)) + frame;
        /* If the new frame is shorter, erase from the cursor to the
           end of the screen to remove the remainder of the old
           frame. */
        if (screen->altScreen || lines.size() < screen->linesShown)
            s += "\e[J";
        /* Disable auto-wrap (DECAWM) while drawing the frame so a line can never
           wrap onto a second physical row if wcwidth and the terminal disagree. */
        writeToStderr(isTTY ? ("\e[?7l" + s + "\e[?7h") : s);

        screen->lastFrame = std::move(frame);
        screen->linesShown = lines.size();
    }

    /**
     * Return the escape sequence that moves the cursor to the start of
     * the first line of a frame of `linesShown` lines.
     */
    static std::string cursorToFrameStart(size_t linesShown)
    {
        /* Move the cursor up N lines (`\e[<N>A`), then to the start of
           the line. */
        return linesShown > 1 ? fmt("\e[%dA\r", linesShown - 1) : "\r";
    }

    void invalidateRedrawCache()
    {
        screen_.lock()->lastFrame.reset();
    }

    /**
     * Erase the frame, leaving the cursor at the start of an empty
     * line, then print `s` there. On the alternate screen, `s` is
     * deferred until we leave the alternate screen instead.
     */
    void clearProgressDisplay(std::string_view s = "")
    {
        auto screen(screen_.lock());
        if (screen->altScreen) {
            defer(*screen, false, s);
            return;
        }
        clearProgressDisplay(*screen);
        writeToStderr(s);
    }

    static void clearProgressDisplay(Screen & screen)
    {
        writeToStderr(screen.linesShown > 1 ? cursorToFrameStart(screen.linesShown) + "\e[J" : std::string("\r\e[K"));
        screen.lastFrame.reset();
        screen.linesShown = 0;
    }

    static void defer(Screen & screen, bool toStdout, std::string_view s)
    {
        if (s.empty())
            return;
        if (!screen.deferredOutput.empty() && screen.deferredOutput.back().toStdout == toStdout)
            screen.deferredOutput.back().data += s;
        else
            screen.deferredOutput.push_back({.toStdout = toStdout, .data = std::string(s)});
        if (!toStdout) {
            for (auto & line : tokenizeString<std::vector<std::string>>(s, "\n"))
                screen.recentLog.push_back(std::move(line));
            while (screen.recentLog.size() > maxRecentLog)
                screen.recentLog.pop_front();
        }
    }

    /**
     * Switch to the terminal's alternate screen, which we can use in
     * its entirety without disturbing the normal screen. Output written
     * while on the alternate screen is deferred until
     * `leaveAltScreen()`.
     */
    void enterAltScreen()
    {
        auto screen(screen_.lock());
        if (screen->altScreen)
            return;
        /* Erase the frame on the normal screen first, so there is no
           stale frame when we come back. */
        clearProgressDisplay(*screen);
        writeToStderr("\e[?1049h");
        screen->altScreen = true;
    }

    /**
     * Switch back to the normal screen and write the output deferred
     * while on the alternate screen.
     */
    void leaveAltScreen()
    {
        auto screen(screen_.lock());
        if (!screen->altScreen)
            return;
        writeToStderr("\e[?1049l");
        screen->altScreen = false;
        screen->lastFrame.reset();
        screen->linesShown = 0;
        for (auto & output : screen->deferredOutput) {
            if (output.toStdout) {
                try {
                    writeFull(getStandardOutput(), output.data, false);
                } catch (SystemError &) {
                }
            } else
                writeToStderr(output.data);
        }
        screen->deferredOutput.clear();
        screen->recentLog.clear();
    }

    bool isOnAltScreen()
    {
        return screen_.lock()->altScreen;
    }

    /**
     * Return the last `n` lines of log output written while on the
     * alternate screen.
     */
    std::vector<std::string> getRecentLog(size_t n)
    {
        auto screen(screen_.lock());
        n = std::min(n, screen->recentLog.size());
        return {screen->recentLog.end() - n, screen->recentLog.end()};
    }

    std::chrono::milliseconds draw(State & state) noexcept
    {
        auto nextWakeup = std::chrono::milliseconds::max();

        state.haveUpdate = false;
        if (state.isPaused() || !state.active)
            return nextWakeup;

        auto lines = renderFrame(state, std::chrono::steady_clock::now(), nextWakeup);

        /* Don't draw more lines than fit in the terminal, since then
           we can't move the cursor back to the start of the frame. On
           the alternate screen, we draw from the top of the screen, so
           we can use every row. */
        auto rows = getWindowSize().first;
        size_t maxRows = isOnAltScreen() ? rows : rows - 1;
        if (rows > 1 && lines.size() > maxRows)
            lines.resize(maxRows);

        /* Truncate lines to the terminal width. In multi-line frames,
           leave the last column empty: writing a newline after a line
           that fills the entire width causes some terminals to move
           the cursor down two lines (once to wrap, once for the
           newline), so we would lose track of the cursor position. */
        auto width = getWindowWidth();
        if (lines.size() > 1 && width > 1 && width != std::numeric_limits<decltype(width)>::max())
            width--;
        for (auto & line : lines) {
            for (char & c : line)
                if (c == '\n' || c == '\v' || c == '\f')
                    c = ' ';
            line = filterANSIEscapes(line, false, width);
        }

        redraw(lines);

        return nextWakeup;
    }

    struct ActivityStats
    {
        uint64_t done = 0;
        uint64_t expected = 0;
        uint64_t running = 0;
        uint64_t failed = 0;
    };

    /**
     * Get the aggregate progress of all activities of type `type`,
     * including those that have finished.
     */
    static ActivityStats getActivityStats(State & state, ActivityType type)
    {
        auto & act = state.activitiesByType[type];
        ActivityStats stats{.done = act.done, .expected = act.done, .failed = act.failed};
        for (auto & j : act.its) {
            stats.done += j.second->done;
            stats.expected += j.second->expected;
            stats.running += j.second->running;
            stats.failed += j.second->failed;
        }
        stats.expected = std::max(stats.expected, act.expected);
        return stats;
    }

    void writeToStdout(std::string_view s) override
    {
        auto state(state_.lock());
        if (state->active) {
            {
                /* If stdout is the terminal, defer the output while on
                   the alternate screen. */
                auto screen(screen_.lock());
                if (screen->altScreen) {
                    if (nix::isTTY(getStandardOutput()))
                        defer(*screen, true, std::string(s) + "\n");
                    else
                        Logger::writeToStdout(s);
                    return;
                }
            }
            clearProgressDisplay();
            Logger::writeToStdout(s);
            draw(*state);
        } else {
            Logger::writeToStdout(s);
        }
    }

    std::optional<char> ask(std::string_view msg) override
    {
        auto state(state_.lock());
        if (!state->active)
            return {};
        suspendInput(*state);
        clearProgressDisplay(fmt("%s ", msg));
        unhideCursorIfNeeded();
        auto s = trim(readLine(getStandardInput(), true));
        hideCursorIfNeeded();
        if (!state->isPaused())
            resumeInput(*state);
        if (s.size() != 1)
            return {};
        draw(*state);
        return s[0];
    }

    void setPrintBuildLogs(bool printBuildLogs) override
    {
        this->printBuildLogs = printBuildLogs;
    }
};

/**
 * The classic one-line progress bar, showing the number of builds,
 * downloads etc. and the most recently started activity.
 */
class ProgressBar final : public ProgressBarBase
{
public:

    ProgressBar(bool isTTY)
        : ProgressBarBase(isTTY)
    {
    }

    ~ProgressBar()
    {
        stop();
    }

private:

    std::vector<std::string> renderFrame(
        State & state, std::chrono::steady_clock::time_point now, std::chrono::milliseconds & nextWakeup) override
    {
        std::string line;

        std::string status = getStatus(state);
        if (!status.empty()) {
            line += '[';
            line += status;
            line += "]";
        }

        if (!state.activities.empty()) {
            if (!status.empty())
                line += " ";
            auto i = state.activities.rbegin();

            while (i != state.activities.rend()) {
                if (i->visible && (!i->s.empty() || !i->lastLine.empty())) {
                    /* Don't show activities until some time has
                       passed, to avoid displaying very short
                       activities. */
                    auto delay = std::chrono::milliseconds(10);
                    if (i->startTime + delay < now)
                        break;
                    else
                        nextWakeup = std::min(
                            nextWakeup,
                            std::chrono::duration_cast<std::chrono::milliseconds>(delay - (now - i->startTime)));
                }
                ++i;
            }

            if (i != state.activities.rend()) {
                line += i->s;
                if (!i->phase.empty()) {
                    line += " (";
                    line += i->phase;
                    line += ")";
                }
                if (!i->lastLine.empty()) {
                    if (!i->s.empty())
                        line += ": ";
                    line += i->lastLine;
                }
            }
        }

        return {std::move(line)};
    }

    std::string getStatus(State & state) noexcept
    {
        std::string res;

        auto renderActivity =
            [&] [[nodiscard]] (
                ActivityType type, const std::string & itemFmt, const std::string & numberFmt = "%d", double unit = 1) {
                auto [done, expected, running, failed] = getActivityStats(state, type);

                std::string s;

                if (running || done || expected || failed) {
                    if (running)
                        if (expected != 0)
                            s =
                                fmt(ANSI_BLUE + numberFmt + ANSI_NORMAL "/" ANSI_GREEN + numberFmt + ANSI_NORMAL "/"
                                        + numberFmt,
                                    running / unit,
                                    done / unit,
                                    expected / unit);
                        else
                            s =
                                fmt(ANSI_BLUE + numberFmt + ANSI_NORMAL "/" ANSI_GREEN + numberFmt + ANSI_NORMAL,
                                    running / unit,
                                    done / unit);
                    else if (expected != done)
                        if (expected != 0)
                            s = fmt(ANSI_GREEN + numberFmt + ANSI_NORMAL "/" + numberFmt, done / unit, expected / unit);
                        else
                            s = fmt(ANSI_GREEN + numberFmt + ANSI_NORMAL, done / unit);
                    else
                        s = fmt(done ? ANSI_GREEN + numberFmt + ANSI_NORMAL : numberFmt, done / unit);
                    s = fmt(itemFmt, s);

                    if (failed)
                        s += fmt(" (" ANSI_RED "%d failed" ANSI_NORMAL ")", failed / unit);
                }

                return s;
            };

        auto renderSizeActivity = [&] [[nodiscard]] (ActivityType type, const std::string & itemFmt = "%s") {
            auto [done, expected, running, failed] = getActivityStats(state, type);

            std::optional<SizeUnit> commonUnit;
            std::string s;

            if (running || done || expected || failed) {
                if (running)
                    if (expected != 0) {
                        commonUnit = getCommonSizeUnit({(int64_t) running, (int64_t) done, (int64_t) expected});
                        s =
                            fmt(ANSI_BLUE "%s" ANSI_NORMAL "/" ANSI_GREEN "%s" ANSI_NORMAL "/%s",
                                commonUnit ? renderSizeWithoutUnit(running, *commonUnit) : renderSize(running),
                                commonUnit ? renderSizeWithoutUnit(done, *commonUnit) : renderSize(done),
                                commonUnit ? renderSizeWithoutUnit(expected, *commonUnit) : renderSize(expected));
                    } else {
                        commonUnit = getCommonSizeUnit({(int64_t) running, (int64_t) done});
                        s =
                            fmt(ANSI_BLUE "%s" ANSI_NORMAL "/" ANSI_GREEN "%s" ANSI_NORMAL,
                                commonUnit ? renderSizeWithoutUnit(running, *commonUnit) : renderSize(running),
                                commonUnit ? renderSizeWithoutUnit(done, *commonUnit) : renderSize(done));
                    }
                else if (expected != done)
                    if (expected != 0) {
                        commonUnit = getCommonSizeUnit({(int64_t) done, (int64_t) expected});
                        s =
                            fmt(ANSI_GREEN "%s" ANSI_NORMAL "/%s",
                                commonUnit ? renderSizeWithoutUnit(done, *commonUnit) : renderSize(done),
                                commonUnit ? renderSizeWithoutUnit(expected, *commonUnit) : renderSize(expected));
                    } else {
                        commonUnit = getSizeUnit(done);
                        s = fmt(ANSI_GREEN "%s" ANSI_NORMAL, renderSizeWithoutUnit(done, *commonUnit));
                    }
                else {
                    commonUnit = getSizeUnit(done);
                    s = fmt(done ? ANSI_GREEN "%s" ANSI_NORMAL : "%s", renderSizeWithoutUnit(done, *commonUnit));
                }

                if (commonUnit)
                    s = fmt("%s %siB", s, getSizeUnitSuffix(*commonUnit));

                s = fmt(itemFmt, s);

                if (failed)
                    s += fmt(" (" ANSI_RED "%s failed" ANSI_NORMAL ")", renderSize(failed));
            }

            return s;
        };

        auto maybeAppendToResult = [&](std::string_view s) {
            if (s.empty())
                return;
            if (!res.empty())
                res += ", ";
            res += s;
        };

        auto showActivity =
            [&](ActivityType type, const std::string & itemFmt, const std::string & numberFmt = "%d", double unit = 1) {
                maybeAppendToResult(renderActivity(type, itemFmt, numberFmt, unit));
            };

        showActivity(actBuilds, "%s built");

        auto s1 = renderActivity(actCopyPaths, "%s copied");
        auto s2 = renderSizeActivity(actCopyPath);

        if (!s1.empty() || !s2.empty()) {
            if (!res.empty())
                res += ", ";
            if (s1.empty())
                res += "0 copied";
            else
                res += s1;
            if (!s2.empty()) {
                res += " (";
                res += s2;
                res += ')';
            }
        }

        maybeAppendToResult(renderSizeActivity(actFileTransfer, "%s DL"));

        {
            auto s = renderActivity(actOptimiseStore, "%s paths optimised");
            if (s != "") {
                s += fmt(", %s / %d inodes freed", renderSize(state.bytesLinked), state.filesLinked);
                if (!res.empty())
                    res += ", ";
                res += s;
            }
        }

        for (auto & [_, i] : state.activitiesByType[actStringly].its) {
            if (!i->gc || !i->gc->haveProgress)
                continue;
            auto & gc = *i->gc;
            if (gc.dryRun)
                maybeAppendToResult(fmt("%d paths alive, %d paths dead", gc.alive, gc.deleted));
            else
                maybeAppendToResult(
                    fmt("%d paths alive, %d paths deleted, %s freed", gc.alive, gc.deleted, renderSize(gc.bytesFreed)));
        }

        // FIXME: don't show "done" paths in green.
        showActivity(actVerifyPaths, "%s paths verified");

        if (state.corruptedPaths) {
            if (!res.empty())
                res += ", ";
            res += fmt(ANSI_RED "%d corrupted" ANSI_NORMAL, state.corruptedPaths);
        }

        if (state.untrustedPaths) {
            if (!res.empty())
                res += ", ";
            res += fmt(ANSI_RED "%d untrusted" ANSI_NORMAL, state.untrustedPaths);
        }

        return res;
    }
};

static std::string renderDuration(std::chrono::steady_clock::duration d)
{
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(d).count();
    if (secs < 60)
        return fmt("%ds", secs);
    if (secs < 3600)
        return fmt("%dm%02ds", secs / 60, secs % 60);
    return fmt("%dh%02dm", secs / 3600, (secs / 60) % 60);
}

static std::string repeat(std::string_view s, size_t n)
{
    std::string res;
    res.reserve(s.size() * n);
    for (size_t i = 0; i < n; ++i)
        res += s;
    return res;
}

/**
 * A multi-line progress indicator that shows a section with a
 * progress bar and a list of running items for each kind of work
 * (downloads, substitutions, builds, ...), plus a list of other
 * running activities.
 */
class ProgressIndicator : public ProgressBarBase
{
protected:
    const std::chrono::steady_clock::time_point startTime = std::chrono::steady_clock::now();

    /**
     * The maximum height of the progress indicator, as a percentage of
     * the height of the terminal, but at least `minLines`.
     */
    static constexpr size_t maxHeightPercent = 30;
    static constexpr size_t minLines = 8;

    virtual size_t getMaxHeightPercent() const
    {
        return maxHeightPercent;
    }

    virtual size_t getMinLines() const
    {
        return minLines;
    }

    /**
     * Don't show activities in the list of other activities until
     * they've been running for this long, to avoid flicker.
     */
    static constexpr auto otherActivityDelay = std::chrono::milliseconds(300);

    /**
     * Interval between spinner updates.
     */
    static constexpr auto spinnerInterval = std::chrono::milliseconds(100);

    /**
     * Whether the help text is shown. Protected by the state lock.
     */
    bool helpShown = false;

    /**
     * If set, the display is paused, and these are the sections to
     * show instead of the current progress. Protected by the state
     * lock.
     */
    std::optional<std::vector<std::string>> frozenSections;

    /**
     * Whether full-screen mode is enabled, in which case we use the
     * entire alternate screen. Protected by the state lock.
     */
    bool fullScreen = false;

    /**
     * Whether we're currently reading keyboard input.
     */
    std::atomic<bool> inputEnabled = false;

#ifndef _WIN32
    struct Input
    {
        /**
         * Whether the input thread may read from stdin. If true, the
         * terminal has been put in non-canonical mode.
         */
        bool enabled = false;

        /**
         * The terminal settings to restore when input is disabled.
         */
        std::optional<struct termios> savedTermAttrs;

        /**
         * Set when stdin has reached EOF or the progress indicator is
         * being destroyed.
         */
        bool quit = false;
    };

    Sync<Input> input_;

    std::condition_variable inputCV;

    /**
     * Used to wake up the input thread from `poll()` when input is
     * disabled.
     */
    Pipe wakeupPipe;

    std::thread inputThread;
#endif

    /**
     * The minimum interval between queries for active builds.
     */
    static constexpr auto minActiveBuildsInterval = std::chrono::seconds(1);

    /**
     * Information about the running local builds, obtained from
     * `QueryActiveBuildsStore::queryActiveBuilds()` by the active
     * builds thread. Note: when both are needed, the state lock must
     * be acquired first.
     */
    struct ActiveBuilds
    {
        struct Build
        {
            ActiveBuildInfo info;

            /**
             * The CPU usage (in percent of one core) since the
             * previous sample, if any.
             */
            std::optional<double> cpuUsage;
        };

        /**
         * The active builds, keyed by derivation path.
         */
        std::map<std::string, Build> builds;

        bool quit = false;
    };

    Sync<ActiveBuilds> activeBuilds_;

    std::condition_variable activeBuildsCV;

    std::thread activeBuildsThread;

public:

    ProgressIndicator(bool isTTY)
        : ProgressBarBase(isTTY)
    {
    }

    ~ProgressIndicator()
    {
        stop();
#ifndef _WIN32
        if (inputThread.joinable()) {
            input_.lock()->quit = true;
            inputCV.notify_one();
            writeFull(wakeupPipe.writeSide.get(), "x", false);
            inputThread.join();
        }
#endif
        if (activeBuildsThread.joinable()) {
            activeBuilds_.lock()->quit = true;
            activeBuildsCV.notify_one();
            activeBuildsThread.join();
        }
    }

    /**
     * Start the thread that periodically queries the store for
     * information about running local builds (as shown by `nix ps`).
     */
    void startActiveBuildsThread()
    {
        if (!isTTY)
            return;

        activeBuildsThread = std::thread([this]() {
            try {
                activeBuildsThreadMain();
            } catch (...) {
                ignoreExceptionInDestructor();
            }
        });
    }

private:

    /**
     * Whether there are local builds for which we want to show
     * information.
     */
    bool wantActiveBuilds(State & state)
    {
        if (!state.active || state.isPaused() || frozenSections)
            return false;
        auto i = state.activitiesByType.find(actBuild);
        if (i == state.activitiesByType.end())
            return false;
        for (auto & [id, act] : i->second.its)
            if (act->drvPath && act->machineName.empty())
                return true;
        return false;
    }

    void activeBuildsThreadMain()
    {
        auto interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(minActiveBuildsInterval);

        /* The CPU times of the builds in the previous sample. */
        std::map<std::string, std::chrono::microseconds> prevCpuTimes;
        std::optional<std::chrono::steady_clock::time_point> prevSample;

        while (true) {
            {
                auto activeBuilds(activeBuilds_.lock());
                activeBuilds.wait_for(activeBuildsCV, interval, [&] { return activeBuilds->quit; });
                if (activeBuilds->quit)
                    return;
            }

            if (!wantActiveBuilds(*state_.lock())) {
                activeBuilds_.lock()->builds.clear();
                prevCpuTimes.clear();
                prevSample.reset();
                continue;
            }

            auto store = progressBarStore->lock()->lock();
            if (!store)
                continue;

            auto queryStore = dynamic_cast<QueryActiveBuildsStore *>(&*store);
            if (!queryStore)
                return;

            /* Note: this may call the logger (e.g. to show messages
               from the daemon), so we must not hold any locks. If the
               query fails (e.g. because the daemon is too old), give
               up. */
            auto before = std::chrono::steady_clock::now();
            std::vector<ActiveBuildInfo> infos;
            try {
                infos = queryStore->queryActiveBuilds();
            } catch (...) {
                return;
            }
            auto now = std::chrono::steady_clock::now();

            /* Don't spend more than ~10% of the time querying. */
            interval = std::max<std::chrono::steady_clock::duration>(minActiveBuildsInterval, (now - before) * 10);

            /* Compute the CPU usage since the previous sample. A build
               that wasn't in the previous sample started after it, so
               all of its CPU time was consumed in this interval. */
            auto elapsed = prevSample ? std::chrono::duration_cast<std::chrono::microseconds>(now - *prevSample)
                                      : std::chrono::microseconds(0);

            std::map<std::string, ActiveBuilds::Build> builds;
            decltype(prevCpuTimes) cpuTimes;

            for (auto & info : infos) {
                auto drvPath = store->printStorePath(info.derivation);
                auto cpuTime = info.getCpuTime();
                std::optional<double> cpuUsage;
                if (elapsed.count() > 0) {
                    auto prev = prevCpuTimes.find(drvPath);
                    auto prevTime = prev == prevCpuTimes.end() ? std::chrono::microseconds(0) : prev->second;
                    cpuUsage = std::max<double>((cpuTime - prevTime).count(), 0) * 100.0 / elapsed.count();
                }
                cpuTimes[drvPath] = cpuTime;
                builds.insert_or_assign(drvPath, ActiveBuilds::Build{.info = std::move(info), .cpuUsage = cpuUsage});
            }

            prevCpuTimes = std::move(cpuTimes);
            prevSample = now;

            activeBuilds_.lock()->builds = std::move(builds);

            update(*state_.lock());
        }
    }

public:

    /**
     * Start reading keyboard input, if stdin is a terminal.
     */
    void startInput()
    {
#ifndef _WIN32
        if (!isTTY || !isatty(STDIN_FILENO))
            return;

        wakeupPipe.create();

        inputThread = std::thread([this]() {
            try {
                inputThreadMain();
            } catch (...) {
                ignoreExceptionInDestructor();
            }
        });

        auto state(state_.lock());
        if (state->active && !state->isPaused())
            resumeInput(*state);
#endif
    }

protected:

#ifndef _WIN32
    void suspendInput(State & state) override
    {
        leaveAltScreen();

        auto input(input_.lock());
        if (!input->enabled)
            return;
        input->enabled = false;
        inputEnabled = false;
        if (input->savedTermAttrs) {
            tcsetattr(STDIN_FILENO, TCSANOW, &*input->savedTermAttrs);
            input->savedTermAttrs.reset();
        }
        /* Interrupt the input thread's poll(). */
        writeFull(wakeupPipe.writeSide.get(), "x", false);
        update(state);
    }

    void resumeInput(State & state) override
    {
        if (!inputThread.joinable())
            return;

        auto input(input_.lock());
        if (input->enabled || input->quit)
            return;

        /* Don't touch the terminal if we're in the background, since
           that would cause SIGTTOU/SIGTTIN. */
        if (tcgetpgrp(STDIN_FILENO) != getpgrp())
            return;

        /* Disable line buffering and echoing so we get keys
           immediately. Note that we keep ISIG enabled, so Ctrl-C and
           Ctrl-Z still send signals, and OPOST, so we don't need to
           translate "\n" to "\r\n". */
        struct termios term;
        if (tcgetattr(STDIN_FILENO, &term))
            return;
        input->savedTermAttrs = term;
        term.c_lflag &= ~(ICANON | ECHO);
        term.c_cc[VMIN] = 1;
        term.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &term)) {
            input->savedTermAttrs.reset();
            return;
        }

        input->enabled = true;
        inputEnabled = true;
        inputCV.notify_one();

        if (fullScreen)
            enterAltScreen();

        update(state);
    }

    void inputThreadMain()
    {
        while (true) {
            {
                auto input(input_.lock());
                while (!input->quit && !input->enabled)
                    input.wait(inputCV);
                if (input->quit)
                    return;
            }

            std::array<struct pollfd, 2> fds{{
                {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0},
                {.fd = wakeupPipe.readSide.get(), .events = POLLIN, .revents = 0},
            }};

            if (poll(fds.data(), fds.size(), -1) == -1) {
                if (errno == EINTR)
                    continue;
                throw SysError("polling for keyboard input");
            }

            if (fds[1].revents & POLLIN) {
                char buf[64];
                [[maybe_unused]] auto n = ::read(wakeupPipe.readSide.get(), buf, sizeof(buf));
                continue;
            }

            if (!fds[0].revents)
                continue;

            char c;
            {
                /* Read while holding the lock, so that we don't
                   consume input after `suspendInput()` has
                   returned. */
                auto input(input_.lock());
                if (!input->enabled)
                    continue;
                auto n = ::read(STDIN_FILENO, &c, 1);
                if (n == -1 && errno == EINTR)
                    continue;
                if (n != 1) {
                    /* EOF or error, so stop reading. */
                    input->quit = true;
                    return;
                }
            }

            handleKey(c);
        }
    }

    void handleKey(char c)
    {
        c = std::tolower((unsigned char) c);

        if (c == 'q') {
            /* Note: this calls the interrupt callback, which calls
               pause(), so we must not hold the state lock. */
            unix::triggerInterrupt();
            return;
        }

        auto state(state_.lock());

        switch (c) {

        case 'l':
            printBuildLogs = !printBuildLogs;
            log(*state,
                lvlError,
                printBuildLogs ? ANSI_BOLD "Enabling build logs." : ANSI_BOLD "Disabling build logs.");
            break;

        case 'v':
        case '+':
        case '=':
            if (verbosity < lvlVomit) {
                verbosity = (Verbosity) (verbosity + 1);
                log(*state, lvlError, ANSI_BOLD "Increasing verbosity.");
            }
            break;

        case '-':
            if (verbosity > lvlError) {
                verbosity = (Verbosity) (verbosity - 1);
                log(*state, lvlError, ANSI_BOLD "Decreasing verbosity.");
            }
            break;

        case 'h':
        case '?':
            helpShown = !helpShown;
            update(*state);
            break;

        case 'p':
        case ' ':
            if (frozenSections)
                frozenSections.reset();
            else {
                auto nextWakeup = std::chrono::milliseconds::max();
                frozenSections = renderSections(
                    *state, std::chrono::steady_clock::now(), nextWakeup, getMaxLines(renderTrailer(true).size()));
            }
            update(*state);
            break;

        case 'f':
            fullScreen = !fullScreen;
            if (fullScreen)
                enterAltScreen();
            else
                leaveAltScreen();
            update(*state);
            break;
        }
    }
#endif

    /**
     * Render the statistics of a running build: the number of
     * processes, CPU usage and memory usage.
     */
    static std::vector<std::string> renderActiveBuildStats(const ActiveBuilds::Build & build)
    {
        auto & info = build.info;
        std::vector<std::string> res;
        auto n = info.processes.size();
        res.push_back(fmt("%d %s", n, n == 1 ? "process" : "processes"));
        if (build.cpuUsage)
            res.push_back(fmt("%.0f%% CPU", *build.cpuUsage));
        if (auto rss = info.getRss())
            res.push_back(renderSize(*rss));
        return res;
    }

    /**
     * Return the program name of the most recently started process of
     * a running build, other than the builder's main process (if there
     * are others).
     */
    static std::optional<std::string> getLatestProgram(const ActiveBuilds::Build & build)
    {
        auto & info = build.info;
        const ActiveBuildInfo::ProcessInfo * latest = nullptr;
        for (auto & process : info.processes)
            if (!latest || (latest->pid == info.mainPid) || (process.pid != info.mainPid && process.pid > latest->pid))
                latest = &process;
        if (!latest || latest->argv.empty())
            return std::nullopt;
        auto & argv = latest->argv;
        /* Note: some processes overwrite their argv with a free-form
           title (like "sshd: user"), so only use the first word. */
        auto words = tokenizeString<std::vector<std::string>>(argv[0]);
        if (words.empty())
            return std::nullopt;
        auto program = std::string(baseNameOf(words[0]));
        /* For scripts (e.g. the gcc wrapper), show the name of the
           script rather than of the interpreter. */
        static const std::set<std::string, std::less<>> interpreters = {"sh", "bash", "dash", "perl", "python3"};
        if (argv.size() >= 2 && interpreters.contains(program) && !argv[1].empty() && argv[1][0] != '-')
            program = baseNameOf(argv[1]);
        return program;
    }

    /**
     * Return the maximum number of lines that the sections (and in
     * full-screen mode, the log) may occupy, given that the trailer
     * (see `renderTrailer()`) has `trailerLines` lines.
     */
    size_t getMaxLines(size_t trailerLines)
    {
        size_t rows = getWindowSize().first;
        if (rows == 0)
            rows = 24;
        /* In full-screen mode, everything must fit on the screen. */
        if (isOnAltScreen())
            return rows > trailerLines ? rows - trailerLines : 0;
        auto maxLines = std::max(getMinLines(), rows * getMaxHeightPercent() / 100);
        /* Leave room for the "Type 'h' for help" line. The help text
           is shown in addition to the sections. */
        if (inputEnabled && !helpShown)
            maxLines--;
        return maxLines;
    }

    /**
     * Render the lines shown below the sections: the pause message,
     * and the help text or a hint on how to show it.
     */
    std::vector<std::string> renderTrailer(bool paused)
    {
        std::vector<std::string> lines;

        if (paused)
            lines.push_back(ANSI_BOLD "Display paused. Press 'p' or space to resume.");

        if (inputEnabled) {
            if (helpShown) {
                lines.push_back(ANSI_BOLD "The following keys are available:");
                lines.push_back(
                    fmt("  " ANSI_BOLD "l" ANSI_NORMAL "  %s build logs", printBuildLogs ? "hide" : "show"));
                lines.push_back("  " ANSI_BOLD "v" ANSI_NORMAL "  increase verbosity");
                lines.push_back("  " ANSI_BOLD "-" ANSI_NORMAL "  decrease verbosity");
                lines.push_back(fmt("  " ANSI_BOLD "p" ANSI_NORMAL "  %s the display", paused ? "resume" : "pause"));
                lines.push_back(
                    fmt("  " ANSI_BOLD "f" ANSI_NORMAL "  %s full-screen mode", fullScreen ? "leave" : "enter"));
                lines.push_back("  " ANSI_BOLD "h" ANSI_NORMAL "  hide this help");
                lines.push_back("  " ANSI_BOLD "q" ANSI_NORMAL "  quit");
            } else if (!paused)
                lines.push_back(ANSI_FAINT "Type 'h' for help.");
        }

        return lines;
    }

    std::vector<std::string> renderFrame(
        State & state, std::chrono::steady_clock::time_point now, std::chrono::milliseconds & nextWakeup) override
    {
        auto paused = frozenSections.has_value();
        auto trailer = renderTrailer(paused);
        auto maxLines = getMaxLines(trailer.size());

        auto lines = paused ? *frozenSections : renderSections(state, now, nextWakeup, maxLines);

        auto altScreen = isOnAltScreen();

        /* In full-screen mode, show the most recent log output in the
           remaining space, since it's not visible otherwise. */
        if (altScreen && lines.size() + 2 <= maxLines) {
            auto log = getRecentLog(maxLines - lines.size() - 1);
            if (!log.empty()) {
                lines.push_back(ANSI_FAINT "── log ──");
                std::ranges::move(log, std::back_inserter(lines));
            }
        }

        /* Don't show the help hint if there is nothing else to show. */
        if (!lines.empty() || paused || helpShown) {
            /* In full-screen mode, show the trailer at the bottom of
               the screen. */
            if (altScreen && lines.size() < maxLines)
                lines.resize(maxLines);
            std::ranges::move(trailer, std::back_inserter(lines));
        }

        return lines;
    }

    /**
     * A section of the progress indicator, showing the progress of
     * some kind of work.
     */
    struct Section
    {
        /**
         * Lines that are always shown (e.g. a title and progress bar).
         */
        std::vector<std::string> header;

        /**
         * The running items (e.g. builds), in display order. Each item
         * consists of one or more lines.
         */
        std::vector<std::vector<std::string>> items;
    };

    /**
     * Combine the sections into at most `maxLines` lines. Section
     * headers are always shown, even if they exceed `maxLines`. The
     * remaining lines are distributed round-robin among the sections'
     * items, i.e. every section gets to show its first item before any
     * section shows its second item. Hidden items are summarized by a
     * "… and N more" line.
     */
    static std::vector<std::string> layoutSections(const std::vector<Section> & sections, size_t maxLines)
    {
        /* The number of items shown for each section. */
        std::vector<size_t> shown(sections.size(), 0);

        /* Initially, every section with items needs a line saying how
           many items are hidden. */
        size_t used = 0;
        for (auto & section : sections)
            used += section.header.size() + (section.items.empty() ? 0 : 1);

        bool progress = true;
        while (progress) {
            progress = false;
            for (auto [n, section] : enumerate(sections)) {
                if (shown[n] == section.items.size())
                    continue;
                /* If this is the last item, we don't need the "… and N
                   more" line anymore. */
                auto height = section.items[shown[n]].size();
                auto delta = height - (shown[n] + 1 == section.items.size() ? 1 : 0);
                if (used + delta > maxLines)
                    continue;
                used += delta;
                shown[n]++;
                progress = true;
            }
        }

        std::vector<std::string> lines;
        for (auto [n, section] : enumerate(sections)) {
            std::ranges::copy(section.header, std::back_inserter(lines));
            for (size_t i = 0; i < shown[n]; ++i)
                std::ranges::copy(section.items[i], std::back_inserter(lines));
            auto hidden = section.items.size() - shown[n];
            if (hidden)
                lines.push_back(
                    shown[n] ? fmt(ANSI_FAINT "   … and %d more" ANSI_NORMAL, hidden)
                             : fmt(ANSI_FAINT "   … %d more" ANSI_NORMAL, hidden));
        }
        return lines;
    }

    /**
     * Render the sections showing the progress of each kind of work,
     * using at most `maxLines` lines (see `layoutSections()`).
     */
    virtual std::vector<std::string> renderSections(
        State & state,
        std::chrono::steady_clock::time_point now,
        std::chrono::milliseconds & nextWakeup,
        size_t maxLines)
    {
        std::vector<Section> sections;

        static constexpr std::array<std::string_view, 10> spinner = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
        /* Note: the spinner is padded with a space, since the done
           and fail marks (the same as used by `nix flake check`) are
           two columns wide. */
        auto busyMark = ANSI_BOLD
                        + std::string(
                            spinner
                                [std::chrono::duration_cast<std::chrono::milliseconds>(now - startTime)
                                 / spinnerInterval % spinner.size()])
                        + " " ANSI_NORMAL;
        auto doneMark = "✅";
        auto failMark = "❌";

        bool busy = false;

        auto width = getWindowWidth();
        size_t barWidth = width < 15 ? 10 : std::min(60u, width - 5);

        /* Render a progress bar showing the fraction of failed (red),
           done (green) and running (yellow) items. */
        auto renderBar = [&](uint64_t done, uint64_t failed, uint64_t running, uint64_t expected) {
            expected = std::max(expected, (uint64_t) 1);
            auto chars = [&](uint64_t n) { return (size_t) (barWidth * std::min((double) n / expected, 1.0)); };
            auto chars1 = chars(failed);
            auto chars2 = chars(failed + done);
            auto chars3 = chars(failed + done + running);
            return "   " ANSI_RED + repeat("█", chars1) + ANSI_GREEN + repeat("█", chars2 - chars1) + ANSI_WARNING
                   + repeat("▓", chars3 - chars2) + ANSI_NORMAL + repeat("░", barWidth - chars3);
        };

        auto renderSizes = [&](uint64_t done, uint64_t expected) {
            if (auto unit = getCommonSizeUnit({(int64_t) done, (int64_t) expected}))
                return fmt(
                    "%s/%s %siB",
                    renderSizeWithoutUnit(done, *unit),
                    renderSizeWithoutUnit(expected, *unit),
                    getSizeUnitSuffix(*unit));
            return fmt("%s/%s", renderSize(done), renderSize(expected));
        };

        /* Render the given activities, oldest first. `renderItem`
           returns the lines for an activity. If `isActive` is given,
           show the activities for which it returns true first. */
        auto renderItems = [&](std::vector<ActInfo *> items,
                               auto renderItem,
                               std::function<bool(const ActInfo &)> isActive = nullptr) {
            std::ranges::sort(items, {}, &ActInfo::startTime);
            if (isActive)
                std::ranges::stable_partition(items, [&](ActInfo * act) { return isActive(*act); });
            std::vector<std::vector<std::string>> res;
            for (auto item : items)
                res.push_back(renderItem(*item));
            return res;
        };

        auto getItems = [&](ActivityType type) {
            std::vector<ActInfo *> items;
            for (auto & [id, i] : state.activitiesByType[type].its)
                if (i->visible)
                    items.push_back(&*i);
            return items;
        };

        auto elapsed = [&](const ActInfo & act) {
            auto d = now - act.startTime;
            return d >= std::chrono::seconds(1) ? " " ANSI_FAINT + renderDuration(d) + ANSI_NORMAL : "";
        };

        /* Other activities (e.g. evaluation, fetching flake inputs)
           that don't have their own section. */
        {
            std::vector<ActInfo *> items;
            for (auto & act : state.activities) {
                if (!act.visible || act.s.empty() || act.type == actBuild || act.type == actSubstitute
                    || act.type == actFileTransfer || act.type == actCopyPath)
                    continue;
                if (act.startTime + otherActivityDelay > now) {
                    nextWakeup = std::min(
                        nextWakeup,
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            act.startTime + otherActivityDelay - now));
                    continue;
                }
                items.push_back(&act);
            }
            if (!items.empty())
                busy = true;
            sections.push_back({.items = renderItems(items, [&](const ActInfo & act) -> std::vector<std::string> {
                                    return {fmt("%s %s%s", busyMark, act.s, elapsed(act))};
                                })});
        }

        /* Downloads. Note that this includes the downloads done by
           substitutions, but only other downloads (e.g. flake
           inputs) are listed as items. */
        {
            auto stats = getActivityStats(state, actFileTransfer);
            if (stats.done || stats.expected) {
                auto items = getItems(actFileTransfer);
                bool active = !items.empty() || stats.done < stats.expected;
                busy |= active;
                sections.push_back({
                    .header =
                        {fmt("%s Downloaded %s", active ? busyMark : doneMark, renderSizes(stats.done, stats.expected)),
                         renderBar(stats.done, 0, 0, stats.expected)},
                    .items = renderItems(
                        items,
                        [&](const ActInfo & act) -> std::vector<std::string> {
                            return {
                                fmt("   ‣ %s%s%s",
                                    act.s,
                                    act.expected ? " " + renderSizes(act.done, act.expected) : "",
                                    elapsed(act))};
                        }),
                });
            }
        }

        /* Substitutions. */
        {
            auto paths = getActivityStats(state, actCopyPaths);
            auto bytes = getActivityStats(state, actCopyPath);
            if (paths.done || paths.expected) {
                auto items = getItems(actSubstitute);
                bool active = paths.running || paths.done < paths.expected;
                busy |= active;
                sections.push_back({
                    .header =
                        {fmt("%s Fetched %d/%d paths (%s unpacked)%s",
                             paths.failed && !active ? failMark
                             : active                ? busyMark
                                                     : doneMark,
                             paths.done,
                             paths.expected,
                             renderSizes(bytes.done, bytes.expected),
                             paths.failed ? fmt(", " ANSI_RED "%d failed" ANSI_NORMAL, paths.failed) : ""),
                         renderBar(paths.done, paths.failed, paths.running, paths.expected)},
                    .items = renderItems(
                        items,
                        [&](const ActInfo & act) -> std::vector<std::string> {
                            return {fmt("   ‣ %s%s", act.s, elapsed(act))};
                        }),
                });
            }
        }

        /* Builds. */
        {
            auto builds = getActivityStats(state, actBuilds);
            if (builds.done || builds.expected) {
                auto items = getItems(actBuild);
                bool active = builds.running || builds.done < builds.expected;
                busy |= active;
                Section section;
                section.header.push_back(
                    fmt("%s Built %d/%d derivations%s%s",
                        builds.failed && !active ? failMark
                        : active                 ? busyMark
                                                 : doneMark,
                        builds.done,
                        builds.expected,
                        builds.running ? fmt(", %d running", builds.running) : "",
                        builds.failed ? fmt(", " ANSI_RED "%d failed" ANSI_NORMAL, builds.failed) : ""));
                section.header.push_back(renderBar(builds.done, builds.failed, builds.running, builds.expected));

                auto activeBuilds(activeBuilds_.lock());

                auto getActiveBuild = [&](const ActInfo & act) -> const ActiveBuilds::Build * {
                    if (!act.drvPath || !act.machineName.empty())
                        return nullptr;
                    auto i = activeBuilds->builds.find(*act.drvPath);
                    return i == activeBuilds->builds.end() ? nullptr : &i->second;
                };

                /* Note: build activities are also started for builds
                   that are waiting for a build slot, so show the
                   builds that are actually running first. */
                section.items = renderItems(
                    items,
                    [&](const ActInfo & act) {
                        std::vector<std::string> lines;
                        auto activeBuild = getActiveBuild(act);
                        auto s = fmt("   ‣ %s", act.s);
                        if (!act.phase.empty())
                            s += fmt(" (%s)", act.phase);
                        if (activeBuild) {
                            /* Show the elapsed time and statistics.
                               Use the time at which the build actually
                               started, i.e. not including waiting for a
                               build slot. */
                            std::vector<std::string> stats;
                            auto d = std::chrono::system_clock::now()
                                     - std::chrono::system_clock::from_time_t(activeBuild->info.startTime);
                            if (d >= std::chrono::seconds(1))
                                stats.push_back(renderDuration(d));
                            std::ranges::move(renderActiveBuildStats(*activeBuild), std::back_inserter(stats));
                            s += " " ANSI_FAINT + concatStringsSep(", ", stats);
                            if (auto program = getLatestProgram(*activeBuild))
                                s += fmt(" (%s)", *program);
                            s += ANSI_NORMAL;
                        } else
                            s += elapsed(act);
                        lines.push_back(std::move(s));
                        /* Show the last log line below the build. Note:
                           if build logs are enabled, `lastLine` is not
                           updated. */
                        if (!act.lastLine.empty() && !printBuildLogs)
                            lines.push_back(fmt("     " ANSI_FAINT "> %s" ANSI_NORMAL, act.lastLine));
                        return lines;
                    },
                    [&](const ActInfo & act) {
                        return getActiveBuild(act) || !act.phase.empty() || !act.lastLine.empty();
                    });
                sections.push_back(std::move(section));
            }
        }

        /* Path verification. */
        {
            auto verify = getActivityStats(state, actVerifyPaths);
            if (verify.done || verify.expected) {
                auto bad = std::min(verify.done, state.corruptedPaths + state.untrustedPaths + verify.failed);
                bool active = verify.done < verify.expected;
                busy |= active;
                Section section;
                section.header.push_back(
                    fmt("%s Verified %d/%d paths%s%s%s",
                        active ? busyMark
                        : bad  ? failMark
                               : doneMark,
                        verify.done,
                        verify.expected,
                        state.corruptedPaths ? fmt(", " ANSI_RED "%d corrupted" ANSI_NORMAL, state.corruptedPaths) : "",
                        state.untrustedPaths ? fmt(", " ANSI_RED "%d untrusted" ANSI_NORMAL, state.untrustedPaths) : "",
                        verify.failed ? fmt(", " ANSI_RED "%d failed" ANSI_NORMAL, verify.failed) : ""));
                section.header.push_back(renderBar(verify.done - bad, bad, verify.running, verify.expected));
                sections.push_back(std::move(section));
            }
        }

        /* Store optimisation. */
        {
            auto optimise = getActivityStats(state, actOptimiseStore);
            if (optimise.done || optimise.expected) {
                bool active = optimise.done < optimise.expected;
                busy |= active;
                sections.push_back({
                    .header =
                        {fmt("%s Optimised %d/%d paths, %s / %d inodes freed",
                             active ? busyMark : doneMark,
                             optimise.done,
                             optimise.expected,
                             renderSize(state.bytesLinked),
                             state.filesLinked),
                         renderBar(optimise.done, 0, 0, optimise.expected)},
                });
            }
        }

        /* Keep the spinner and durations moving. */
        if (busy)
            nextWakeup = std::min(nextWakeup, std::chrono::duration_cast<std::chrono::milliseconds>(spinnerInterval));

        return layoutSections(sections, maxLines);
    }
};

/**
 * nom-inspired ANSI colors and Unicode glyphs for `TreeProgressIndicator`.
 */
namespace style {

static constexpr std::string_view yellow = "\e[33m";
static constexpr std::string_view yellowBold = "\e[33;1m";
static constexpr std::string_view green = "\e[32m";
static constexpr std::string_view greenBold = "\e[32;1m";
static constexpr std::string_view blue = "\e[34m";
static constexpr std::string_view redBold = "\e[31;1m";
static constexpr std::string_view magenta = "\e[35m";
static constexpr std::string_view cyan = "\e[36m";
static constexpr std::string_view cyanBold = "\e[36;1m";

/* Status and activity icons (named by purpose). */
static constexpr std::string_view iconRunning = "⏵";
static constexpr std::string_view iconQueued = "⏸";
static constexpr std::string_view iconDone = "⏶";
static constexpr std::string_view iconFailed = "⚠";
static constexpr std::string_view iconDownload = "↓";
static constexpr std::string_view iconUpload = "↑";
static constexpr std::string_view iconCrossStoreTransfer = "⇅";
static constexpr std::string_view iconLocalTransfer = "⇄";
static constexpr std::string_view iconTransferFrom = "←";
static constexpr std::string_view iconTransferTo = "→";
static constexpr std::string_view iconElapsed = "⏱";
static constexpr std::string_view iconRef = "↗";
static constexpr std::string_view iconInRef = "↙";
static constexpr std::string_view iconSummary = "∑";
static constexpr std::string_view iconQueryPathInfo = "?";
static constexpr std::string_view iconVerify = "◉";
static constexpr std::string_view iconOptimise = "◈";
static constexpr std::string_view iconQueryMissing = "¿";
static constexpr std::string_view iconEvaluate = "λ";
static constexpr std::string_view iconLock = "⚷";
static constexpr std::string_view iconHash = "#";
static constexpr std::string_view iconFindGarbage = "◎";
static constexpr std::string_view iconCollectGarbage = "⊘";
static constexpr std::string_view iconGenericActivity = "∗";

/* Box-drawing and punctuation characters (one char per const, named by shape). */
static constexpr std::string_view boxHeavyVertical = "┃";
static constexpr std::string_view boxHeavyUp = "╹";
static constexpr std::string_view boxHeavyHorizontal = "━";
static constexpr std::string_view boxHeavyVerticalRight = "┣";
static constexpr std::string_view boxHeavyUpRight = "┗";
static constexpr std::string_view boxLightVertical = "│";
static constexpr std::string_view middleDot = "·";
static constexpr std::string_view ellipsis = "…";

static bool isLocalStoreUri(std::string_view uri)
{
    if (uri.empty())
        return false;
    if (uri == "local" || uri == "daemon")
        return true;
    try {
        auto ref = StoreReference::parse(std::string(uri));
        return std::visit(
            overloaded{
                [](const StoreReference::Local &) { return true; },
                [](const StoreReference::Daemon &) { return true; },
                [](const StoreReference::Specified & specified) {
                    return (specified.scheme == "local" || specified.scheme == "unix") && specified.authority.empty();
                },
                [](const StoreReference::Auto &) { return false; },
            },
            ref.variant);
    } catch (...) {
        return false;
    }
}

/**
 * Pick transfer direction glyph using both source and destination store URIs:
 *   local -> remote:  ↑ (uploading)
 *   remote -> local:  ↓ (downloading)
 *   local -> local:   ⇄ (local-to-local)
 *   remote -> remote: ⇅ (cross-store)
 */
static std::string_view transferArrow(std::string_view source, std::string_view destination)
{
    bool sourceIsLocal = isLocalStoreUri(source);
    bool destinationIsLocal = isLocalStoreUri(destination);
    if (sourceIsLocal && !destinationIsLocal)
        return iconUpload;
    else if (!sourceIsLocal && destinationIsLocal)
        return iconDownload;
    else if (sourceIsLocal && destinationIsLocal)
        return iconLocalTransfer;
    else if (!sourceIsLocal && !destinationIsLocal)
        return iconCrossStoreTransfer;
    else
        unreachable();
}

/**
 * Format a verbatim store/builder URI in magenta.
 */
static std::string formatUri(std::string_view uri)
{
    return fmt("%s%s" ANSI_NORMAL, magenta, uri);
}

/**
 * Format a store transfer pair using verbatim Nix store URIs, pinning a local
 * store to the left: `local → remote`, `local ← remote`, or `source → destination`.
 */
static std::string formatTransfer(std::string_view source, std::string_view destination)
{
    if (!isLocalStoreUri(source) && isLocalStoreUri(destination))
        return fmt("%s %s %s", formatUri(destination), iconTransferFrom, formatUri(source));
    else
        return fmt("%s %s %s", formatUri(source), iconTransferTo, formatUri(destination));
}

/**
 * Return `(ansiColor, glyph)` for any non-DAG Nix activity using its real
 * `ActivityType` or `actStringly` structured activity name.
 */
static std::pair<std::string_view, std::string_view> activityIcon(ActivityType type, std::string_view name)
{
    switch (type) {
    case actCopyPath:
    case actCopyPaths:
    case actSubstitute:
    case actFileTransfer:
    case actFetchTree:
        return {yellowBold, iconDownload};
    case actQueryPathInfo:
        return {cyanBold, iconQueryPathInfo};
    case actVerifyPaths:
        return {cyanBold, iconVerify};
    case actOptimiseStore:
        return {cyanBold, iconOptimise};
    case actBuild:
    case actBuilds:
    case actPostBuildHook:
        return {yellowBold, iconRunning};
    case actBuildWaiting:
        return {blue, iconQueued};
    case actStringly:
        if (name == "QueryMissing")
            return {cyanBold, iconQueryMissing};
        if (name == "EvaluateFlakeDerivationOutput")
            return {cyanBold, iconEvaluate};
        if (name == "LockFlake")
            return {cyanBold, iconLock};
        if (name == "HashSourcePath")
            return {cyanBold, iconHash};
        if (name == "CopySourcePath")
            return {yellowBold, iconTransferTo};
        if (name == "FindGCRoots" || name == "FindGarbage")
            return {cyanBold, iconFindGarbage};
        if (name == "CollectGarbage" || name == "DeleteGarbage" || name == "DeleteUnusedLinks" || name == "AutoGC")
            return {redBold, iconCollectGarbage};
        return {yellowBold, iconGenericActivity};
    case actRealise:
    case actUnknown:
        return {yellowBold, iconGenericActivity};
    }
    return {yellowBold, iconGenericActivity};
}

} // namespace style

/* -------------------------------------------------------------------------- */
/* Stage 1: Pure dependency graph (`DagGraph`, zero UI or Nix activity state) */
/* -------------------------------------------------------------------------- */

using NodeId = uint32_t;

enum class NodeKind {
    Build,
    Substitute,
};

enum class TerminalState {
    None,
    Done,
    Failed,
};

struct DagNode
{
    NodeKind kind = NodeKind::Build;
    std::string path;
    std::string name;
    TerminalState terminal = TerminalState::None;
    std::string host;
    std::string sourceStore;
    std::string destinationStore;
    std::optional<ActivityId> copyActId;
    bool parsed = false;
    std::vector<NodeId> rawDependencies;
    std::vector<NodeId> children;
};

struct DagGraph
{
    std::vector<DagNode> nodes;
    std::unordered_map<std::string, NodeId> pathToId;
    std::string_view lastCopyArrow;
    uint64_t expectedSubstitutes = 0;
    bool workPending = false;
    bool quit = false;

    std::optional<NodeId> find(const std::string & path) const
    {
        auto entry = pathToId.find(path);
        return entry == pathToId.end() ? std::nullopt : std::optional<NodeId>{entry->second};
    }

    std::pair<NodeId, bool> ensureNode(const std::string & path, NodeKind kind)
    {
        auto [entry, inserted] = pathToId.try_emplace(path, (NodeId) nodes.size());
        if (inserted) {
            DagNode node;
            node.kind = kind;
            node.path = path;
            node.name = std::string(
                kind == NodeKind::Build ? storePathToNameWithoutDrvSuffix(path) : storePathToName(path));
            nodes.push_back(std::move(node));
        }
        return {entry->second, inserted};
    }

    void setRawDependencies(NodeId nodeId, const std::vector<std::string> & dependencyPaths)
    {
        auto & rawDependencies = nodes[nodeId].rawDependencies;
        rawDependencies.clear();
        for (const auto & dependencyPath : dependencyPaths) {
            if (auto dependencyId = find(dependencyPath); dependencyId && *dependencyId != nodeId)
                rawDependencies.push_back(*dependencyId);
        }
    }

    void rebuild()
    {
        const size_t nodeCount = nodes.size();
        std::vector<std::vector<NodeId>> direct(nodeCount);
        {
            std::vector<uint8_t> seen(nodeCount, 0);
            for (NodeId nodeId = 0; nodeId < nodeCount; ++nodeId) {
                auto & dependencies = direct[nodeId];
                for (NodeId dependency : nodes[nodeId].rawDependencies) {
                    if (dependency < nodeCount && dependency != nodeId && !seen[dependency]) {
                        seen[dependency] = 1;
                        dependencies.push_back(dependency);
                    }
                }
                for (NodeId dependency : dependencies)
                    seen[dependency] = 0;
            }
        }

        /* Transitive reduction collapses redundant direct edges in diamond-heavy
           nixpkgs closures while keeping the graph fast on very large builds. */
        std::vector<uint8_t> indirect(nodeCount, 0);
        std::vector<NodeId> queue;

        for (NodeId nodeId = 0; nodeId < nodeCount; ++nodeId) {
            auto & children = nodes[nodeId].children;
            children.clear();
            const auto & dependencies = direct[nodeId];
            if (nodeCount > 512 || dependencies.size() <= 1) {
                children = dependencies;
                continue;
            }
            queue.clear();
            for (NodeId dependency : dependencies) {
                for (NodeId child : direct[dependency]) {
                    if (child != nodeId && !indirect[child]) {
                        indirect[child] = 1;
                        queue.push_back(child);
                    }
                }
            }
            for (size_t queueIndex = 0; queueIndex < queue.size(); ++queueIndex) {
                for (NodeId child : direct[queue[queueIndex]]) {
                    if (child != nodeId && !indirect[child]) {
                        indirect[child] = 1;
                        queue.push_back(child);
                    }
                }
            }
            for (NodeId dependency : dependencies) {
                if (!indirect[dependency])
                    children.push_back(dependency);
            }
            for (NodeId visitedId : queue)
                indirect[visitedId] = 0;
        }
    }
};

/* -------------------------------------------------------------------------- */
/* Pure formatting primitives (value structs, zero Nix logger/DAG coupling)   */
/* -------------------------------------------------------------------------- */

static std::string formatElapsed(std::chrono::steady_clock::duration elapsed)
{
    return elapsed >= std::chrono::seconds(1) ? fmt(" %s %s", style::iconElapsed, renderDuration(elapsed)) : "";
}

static std::string renderColoredSizes(uint64_t done, uint64_t expected, bool active)
{
    if (!active && done == expected) {
        auto unit = getSizeUnit((int64_t) done);
        return fmt(
            "%s%s" ANSI_NORMAL " %s%ciB" ANSI_NORMAL,
            style::greenBold,
            renderSizeWithoutUnit((int64_t) done, unit),
            style::green,
            getSizeUnitSuffix(unit));
    }
    if (auto unit = getCommonSizeUnit({(int64_t) done, (int64_t) expected}))
        return fmt(
            "%s%s" ANSI_NORMAL ANSI_FAINT "/" ANSI_NORMAL "%s%s" ANSI_NORMAL " %s%ciB" ANSI_NORMAL,
            style::yellowBold,
            renderSizeWithoutUnit((int64_t) done, *unit),
            style::greenBold,
            renderSizeWithoutUnit((int64_t) expected, *unit),
            style::green,
            getSizeUnitSuffix(*unit));
    auto doneUnit = getSizeUnit((int64_t) done);
    auto expectedUnit = getSizeUnit((int64_t) expected);
    return fmt(
        "%s%s" ANSI_NORMAL " %s%ciB" ANSI_NORMAL ANSI_FAINT "/" ANSI_NORMAL "%s%s" ANSI_NORMAL " %s%ciB" ANSI_NORMAL,
        style::yellowBold,
        renderSizeWithoutUnit((int64_t) done, doneUnit),
        style::yellow,
        getSizeUnitSuffix(doneUnit),
        style::greenBold,
        renderSizeWithoutUnit((int64_t) expected, expectedUnit),
        style::green,
        getSizeUnitSuffix(expectedUnit));
}

struct TransferView
{
    std::string_view color;
    std::string_view name;
    std::string_view source;
    std::string_view destination;
    std::string_view fallbackHost;
    uint64_t done = 0;
    uint64_t expected = 0;
    std::string_view badge;
    std::optional<std::chrono::steady_clock::duration> elapsed;
};

static std::string formatTransfer(const TransferView & transfer)
{
    bool hasEndpoints = !transfer.source.empty() && !transfer.destination.empty();
    std::string_view arrow =
        hasEndpoints ? style::transferArrow(transfer.source, transfer.destination) : style::iconDownload;
    std::string result = fmt("%s%s %s" ANSI_NORMAL, transfer.color, arrow, transfer.name);
    if (hasEndpoints)
        result += " (" + style::formatTransfer(transfer.source, transfer.destination) + ")";
    else if (!transfer.fallbackHost.empty())
        result += " (" + style::formatUri(transfer.fallbackHost) + ")";
    result += transfer.badge;
    if (transfer.expected > 0)
        result += " " + renderColoredSizes(transfer.done, transfer.expected, true);
    if (transfer.elapsed)
        result += formatElapsed(*transfer.elapsed);
    return result;
}

struct CountGroup
{
    std::string_view color;
    std::string_view symbol;
    std::string_view substituteArrow;
    std::optional<uint64_t> builds;
    std::optional<uint64_t> substitutes;
};

static std::string formatCountGroup(const CountGroup & group)
{
    std::string result = fmt("%s%s", group.color, group.symbol);
    if (group.builds)
        result += fmt(" %d", *group.builds);
    if (group.substitutes)
        result += fmt(" %s %d", group.substituteArrow, *group.substitutes);
    result += ANSI_NORMAL;
    return result;
}

/* -------------------------------------------------------------------------- */
/* Pure flat-tree layout (`TreeItem` + `renderTree`, zero domain knowledge)   */
/* -------------------------------------------------------------------------- */

struct TreeNodeItem
{
    NodeId nodeId = 0;
    bool isRef = false;
    bool collapsible = false;
};

struct TreeDetailItem
{
    std::string_view stemColor = style::blue;
    std::string text;
};

struct TreeTransferItem
{
    std::string_view stemColor = style::blue;
    std::string text;
};

struct TreeItem
{
    std::variant<TreeNodeItem, TreeDetailItem, TreeTransferItem> payload;
    size_t descendantCount = 0; // total descendants immediately following this item in preorder
};

/**
 * Render a flat preorder `TreeItem` forest into terminal lines within `budget`,
 * collapsing queued single-child chains only as needed and invoking `formatNode`
 * lazily for lines that actually fit on screen.
 */
static std::vector<std::string>
renderTree(std::span<const TreeItem> items, size_t budget, auto && formatNode)
{
    std::vector<std::string> lines;
    const std::string verticalPipe = fmt("%s%s " ANSI_NORMAL, style::blue, style::boxHeavyVertical);

    auto singleNodeItem = [](std::span<const TreeItem> span) -> const TreeNodeItem * {
        if (span.empty() || 1 + span[0].descendantCount != span.size())
            return nullptr;
        return std::get_if<TreeNodeItem>(&span[0].payload);
    };

    auto emitSlice =
        [&](this auto && self, std::span<const TreeItem> slice, const std::string & prefix, bool isTop) -> void {
        std::vector<size_t> siblings;
        for (size_t offset = 0; offset < slice.size(); offset += 1 + slice[offset].descendantCount)
            siblings.push_back(offset);

        for (size_t siblingIndex = 0; siblingIndex < siblings.size() && lines.size() < budget; ++siblingIndex) {
            size_t remaining = siblings.size() - siblingIndex;
            if (lines.size() + 1 == budget && remaining > 1) {
                lines.push_back(
                    isTop ? fmt(ANSI_FAINT "%s and %d more roots" ANSI_NORMAL, style::ellipsis, remaining)
                          : fmt("%s%s%s%s" ANSI_NORMAL ANSI_FAINT "%s and %d more" ANSI_NORMAL,
                                prefix,
                                style::blue,
                                style::boxHeavyUpRight,
                                style::boxHeavyHorizontal,
                                style::ellipsis,
                                remaining));
                break;
            }

            const auto & item = slice[siblings[siblingIndex]];
            const auto children = slice.subspan(siblings[siblingIndex] + 1, item.descendantCount);
            const bool isLast = siblingIndex + 1 == siblings.size();

            std::visit(
                overloaded{
                    [&](const TreeDetailItem & detail) {
                        lines.push_back(fmt(
                            "%s%s%s " ANSI_NORMAL ANSI_FAINT "%s" ANSI_NORMAL,
                            prefix,
                            detail.stemColor,
                            (!isLast && lines.size() + 1 < budget) ? style::boxHeavyVertical : style::boxHeavyUp,
                            detail.text));
                    },
                    [&](const TreeTransferItem & transfer) {
                        lines.push_back(fmt(
                            "%s%s%s%s" ANSI_NORMAL "%s",
                            prefix,
                            transfer.stemColor,
                            (!isLast && lines.size() + 1 < budget) ? style::boxHeavyVerticalRight
                                                                   : style::boxHeavyUpRight,
                            style::boxHeavyHorizontal,
                            transfer.text));
                    },
                    [&](const TreeNodeItem & nodeItem) {
                        size_t leadLeaves = 0;
                        bool hasNodeChild = false;
                        for (size_t offset = 0; offset < children.size();
                             offset += 1 + children[offset].descendantCount) {
                            if (std::holds_alternative<TreeNodeItem>(children[offset].payload)) {
                                hasNodeChild = true;
                                break;
                            }
                            leadLeaves++;
                        }

                        std::string line = prefix;
                        if (!isTop)
                            line += fmt(
                                "%s%s%s" ANSI_NORMAL,
                                style::blue,
                                isLast ? style::boxHeavyUpRight : style::boxHeavyVerticalRight,
                                style::boxHeavyHorizontal);
                        line += formatNode(
                            nodeItem.nodeId, nodeItem.isRef, hasNodeChild && lines.size() + 1 + leadLeaves >= budget);
                        lines.push_back(std::move(line));

                        if (children.empty())
                            return;

                        std::string childPrefix = isTop ? "" : prefix + (isLast ? "  " : verticalPipe);

                        /* Collapse queued single-child hops only as needed so the remaining subtree fits. */
                        auto current = children;
                        size_t skipped = 0;
                        if (nodeItem.collapsible) {
                            while (lines.size() + (skipped > 0 ? 1 : 0) + current.size() > budget) {
                                const auto * childNode = singleNodeItem(current);
                                if (!childNode || !childNode->collapsible)
                                    break;
                                auto next = current.subspan(1, current[0].descendantCount);
                                if (!singleNodeItem(next))
                                    break;
                                current = next;
                                skipped++;
                            }
                        }
                        if (skipped > 0 && lines.size() + 1 < budget)
                            lines.push_back(fmt(
                                "%s%s" ANSI_FAINT "%s %d intermediate" ANSI_NORMAL,
                                childPrefix,
                                verticalPipe,
                                style::ellipsis,
                                skipped));

                        self(current, childPrefix, false);
                    },
                },
                item.payload);
        }
    };

    emitSlice(items, "", true);
    return lines;
}

/**
 * A nom-inspired dependency-tree progress indicator (`--log-format tui-tree`).
 *
 * - Populates queued builds and substitutions upfront from `queryMissing()`
 *   (via `notifyProgressBarMissing()`).
 * - Resolves `.drv` build and substitution edges off-thread, applying
 *   transitive reduction so diamond-heavy closures stay compact.
 * - Folds remote-builder hook stages, build-slot waits, post-build hooks,
 *   and cache queries inline onto their respective DAG nodes.
 * - Keeps the top target node pinned to the very first line of the frame
 *   (any non-DAG activities render below the tree, right above the summary).
 * - Reuses `ProgressIndicator`'s interactive keys and `nix ps` stats.
 */
class TreeProgressIndicator final : public ProgressIndicator
{
    Sync<DagGraph> dag_;
    std::condition_variable dagCondition;
    std::thread dagThread;

    static constexpr size_t maxCachedInputDrvs = 512;
    static constexpr size_t maxQueriedSubstituteRefs = 2048;

    size_t getMaxHeightPercent() const override
    {
        return 40;
    }

    size_t getMinLines() const override
    {
        return 10;
    }

    void logActivity(State & state, Verbosity level, ActInfo & act) noexcept override
    {
        /* Keep the scrollback above the top tree node clean; active operations
           render inside the live frame. Still print when paused (e.g. prompts). */
        if (!state.active || state.isPaused())
            ProgressBarBase::logActivity(state, level, act);
    }

    void onActivityStarted(State & state, const ActInfo & act) override
    {
        bool wake = false;
        if (act.type == actBuild && act.drvPath) {
            auto dag(dag_.lock());
            auto [nodeId, inserted] = dag->ensureNode(*act.drvPath, NodeKind::Build);
            dag->nodes[nodeId].terminal = TerminalState::None;
            if (inserted)
                dag->rebuild();
            if (!dag->nodes[nodeId].parsed) {
                dag->workPending = true;
                wake = true;
            }
        } else if (act.type == actSubstitute && act.storePath) {
            auto dag(dag_.lock());
            auto [nodeId, inserted] = dag->ensureNode(*act.storePath, NodeKind::Substitute);
            dag->nodes[nodeId].terminal = TerminalState::None;
            if (!act.substituter.empty())
                dag->nodes[nodeId].host = act.substituter;
            if (inserted)
                dag->rebuild();
            if (!dag->nodes[nodeId].parsed) {
                dag->workPending = true;
                wake = true;
            }
        } else if (
            act.type == actCopyPath && act.storePath && !hasAncestor(state, actBuild, act.parent)
            && !hasAncestor(state, actSubstitute, act.parent)) {
            auto dag(dag_.lock());
            if (!act.srcStore.empty() && !act.dstStore.empty())
                dag->lastCopyArrow = style::transferArrow(act.srcStore, act.dstStore);
            if (auto nodeId = dag->find(*act.storePath)) {
                auto & node = dag->nodes[*nodeId];
                node.terminal = TerminalState::None;
                if (!act.srcStore.empty())
                    node.sourceStore = act.srcStore;
                if (!act.dstStore.empty())
                    node.destinationStore = act.dstStore;
            }
        }
        if (wake)
            dagCondition.notify_one();
    }

    void onActivityStopped(State & state, ActivityId actId, const ActInfo & act) override
    {
        auto markStopped = [&](const std::string & path) {
            auto dag(dag_.lock());
            if (auto nodeId = dag->find(path))
                dag->nodes[*nodeId].terminal = act.actFailed ? TerminalState::Failed : TerminalState::Done;
        };

        if (act.type == actBuild && act.drvPath)
            markStopped(*act.drvPath);
        else if (act.type == actSubstitute && act.storePath)
            markStopped(*act.storePath);
        else if (
            act.type == actCopyPath && act.storePath && !hasAncestor(state, actBuild, act.parent)
            && !hasAncestor(state, actSubstitute, act.parent))
            markStopped(*act.storePath);
        else if (act.type == actCopyPaths) {
            auto dag(dag_.lock());
            for (auto & node : dag->nodes) {
                if (node.copyActId == actId && node.terminal == TerminalState::None)
                    node.terminal = TerminalState::Done;
            }
        }
    }

    void onCopyPathsGraph(
        ActivityId actId,
        const std::string & sourceStore,
        const std::string & destinationStore,
        const nlohmann::json & refs) override
    {
        auto dag(dag_.lock());
        if (!sourceStore.empty() && !destinationStore.empty())
            dag->lastCopyArrow = style::transferArrow(sourceStore, destinationStore);
        for (const auto & [path, _] : refs.items()) {
            NodeId nodeId = dag->ensureNode(path, NodeKind::Substitute).first;
            auto & node = dag->nodes[nodeId];
            node.terminal = TerminalState::None;
            node.parsed = true;
            node.sourceStore = sourceStore;
            node.destinationStore = destinationStore;
            node.copyActId = actId;
        }
        for (const auto & [path, dependencyArray] : refs.items()) {
            NodeId nodeId = *dag->find(path);
            auto & rawDependencies = dag->nodes[nodeId].rawDependencies;
            rawDependencies.clear();
            if (dependencyArray.is_array()) {
                for (const auto & dependency : dependencyArray) {
                    if (dependency.is_string()) {
                        if (auto dependencyId = dag->find(dependency.get<std::string>());
                            dependencyId && *dependencyId != nodeId)
                            rawDependencies.push_back(*dependencyId);
                    }
                }
            }
        }
        dag->rebuild();
    }

    void dagThreadMain()
    {
        /* Thread-local cache mapping input .drv paths to their output store paths. */
        std::unordered_map<std::string, std::vector<std::string>> drvOutputsCache;
        size_t queriedSubstituteCount = 0;

        while (true) {
            {
                auto dag(dag_.lock());
                dag.wait(dagCondition, [&] { return dag->quit || dag->workPending; });
                if (dag->quit)
                    return;
                dag->workPending = false;
            }

            std::shared_ptr<Store> store;
            std::vector<std::string> buildBatch;
            std::vector<std::string> substituteBatch;
            std::unordered_set<std::string> buildSet;
            std::unordered_set<std::string> substituteSet;
            {
                /* Drain progressBarMissing WITHOUT holding dag_ (prevents ABBA deadlock). */
                std::vector<std::string> newWillBuild;
                std::vector<std::string> newWillSubstitute;
                uint64_t newExpectedSubstitutes = 0;
                {
                    auto missing(progressBarMissing->lock());
                    store = missing->store.lock();
                    newWillBuild = std::exchange(missing->willBuild, {});
                    newWillSubstitute = std::exchange(missing->willSubstitute, {});
                    newExpectedSubstitutes = std::exchange(missing->expectedSubstitutes, 0);
                }

                auto dag(dag_.lock());
                dag->expectedSubstitutes += newExpectedSubstitutes;
                bool anyInserted = false;
                for (const auto & drvPath : newWillBuild)
                    anyInserted |= dag->ensureNode(drvPath, NodeKind::Build).second;
                for (const auto & substitutePath : newWillSubstitute)
                    anyInserted |= dag->ensureNode(substitutePath, NodeKind::Substitute).second;

                for (const auto & node : dag->nodes) {
                    if (node.kind == NodeKind::Build) {
                        buildSet.insert(node.path);
                        if (!node.parsed)
                            buildBatch.push_back(node.path);
                    } else {
                        substituteSet.insert(node.path);
                        if (!node.parsed && queriedSubstituteCount + substituteBatch.size() < maxQueriedSubstituteRefs)
                            substituteBatch.push_back(node.path);
                    }
                }
                if (anyInserted && buildBatch.empty() && substituteBatch.empty())
                    dag->rebuild();
            }

            if (buildBatch.empty() && substituteBatch.empty()) {
                update(*state_.lock());
                continue;
            }

            if (!store)
                store = progressBarStore->lock()->lock();
            if (!store)
                continue;

            std::vector<std::pair<std::string, std::vector<std::string>>> resolvedDependencies;

            /* Query substitution reference edges in one batched RPC (hits warm narinfo cache). */
            if (!substituteBatch.empty()) {
                queriedSubstituteCount += substituteBatch.size();
                try {
                    StorePathCAMap pathsMap;
                    for (const auto & substitutePath : substituteBatch)
                        pathsMap.emplace(store->parseStorePath(substitutePath), std::nullopt);
                    SubstitutablePathInfos infos;
                    store->querySubstitutablePathInfos(pathsMap, infos);
                    for (const auto & [path, info] : infos) {
                        auto pathString = store->printStorePath(path);
                        std::vector<std::string> refs;
                        for (const auto & ref : info.references) {
                            auto refPath = store->printStorePath(ref);
                            if (refPath != pathString && substituteSet.contains(refPath))
                                refs.push_back(std::move(refPath));
                        }
                        if (!refs.empty())
                            resolvedDependencies.emplace_back(std::move(pathString), std::move(refs));
                    }
                } catch (...) {
                }
            }

            /* Read queued .drv files to link build -> build and build -> substitute edges. */
            for (const auto & drvPath : buildBatch) {
                std::vector<std::string> dependencies;
                try {
                    auto drv = store->readDerivation(store->parseStorePath(drvPath));
                    dependencies.reserve(drv.inputDrvs.map.size());

                    if (!substituteSet.empty()) {
                        for (const auto & inputSource : drv.inputSrcs) {
                            auto inputSourcePath = store->printStorePath(inputSource);
                            if (substituteSet.contains(inputSourcePath))
                                dependencies.push_back(std::move(inputSourcePath));
                        }
                    }

                    for (const auto & [dependency, _] : drv.inputDrvs.map) {
                        auto dependencyPath = store->printStorePath(dependency);
                        if (buildSet.contains(dependencyPath)) {
                            dependencies.push_back(std::move(dependencyPath));
                            continue;
                        }
                        if (substituteSet.empty())
                            continue;

                        const std::vector<std::string> * outPaths = nullptr;
                        if (auto entry = drvOutputsCache.find(dependencyPath); entry != drvOutputsCache.end()) {
                            outPaths = &entry->second;
                        } else if (drvOutputsCache.size() < maxCachedInputDrvs) {
                            std::vector<std::string> outputs;
                            try {
                                auto dependencyDrv = store->readDerivation(dependency);
                                for (const auto & [_, outAndPath] : dependencyDrv.outputsAndOptPaths(*store)) {
                                    if (outAndPath.second)
                                        outputs.push_back(store->printStorePath(*outAndPath.second));
                                }
                            } catch (...) {
                            }
                            outPaths = &drvOutputsCache.emplace(dependencyPath, std::move(outputs)).first->second;
                        }

                        if (outPaths) {
                            for (const auto & outPath : *outPaths) {
                                if (substituteSet.contains(outPath))
                                    dependencies.push_back(outPath);
                            }
                        }
                    }
                } catch (...) {
                }
                if (!dependencies.empty())
                    resolvedDependencies.emplace_back(drvPath, std::move(dependencies));
            }

            {
                auto dag(dag_.lock());
                for (const auto & path : buildBatch)
                    if (auto nodeId = dag->find(path))
                        dag->nodes[*nodeId].parsed = true;
                for (const auto & path : substituteBatch)
                    if (auto nodeId = dag->find(path))
                        dag->nodes[*nodeId].parsed = true;
                for (const auto & [path, dependencies] : resolvedDependencies)
                    if (auto nodeId = dag->find(path))
                        dag->setRawDependencies(*nodeId, dependencies);
                dag->rebuild();
            }

            update(*state_.lock());
        }
    }

public:

    TreeProgressIndicator(bool isTTY)
        : ProgressIndicator(isTTY)
    {
    }

    ~TreeProgressIndicator()
    {
        stop();
        {
            progressBarMissing->lock()->onNotify = nullptr;
        }
        if (dagThread.joinable()) {
            dag_.lock()->quit = true;
            dagCondition.notify_one();
            dagThread.join();
        }
    }

    void startDagThread()
    {
        if (!isTTY)
            return;

        bool hasPending = false;
        {
            auto missing(progressBarMissing->lock());
            missing->onNotify = [this]() {
                dag_.lock()->workPending = true;
                dagCondition.notify_one();
            };
            hasPending = !missing->willBuild.empty() || !missing->willSubstitute.empty();
        }
        if (hasPending)
            dag_.lock()->workPending = true;

        dagThread = std::thread([this]() {
            try {
                dagThreadMain();
            } catch (...) {
                ignoreExceptionInDestructor();
            }
        });
    }

protected:

    /* ---------------------------------------------------------------------- */
    /* Stage 2: Typed frame view model (`NodeState` variant + `Frame`)        */
    /* ---------------------------------------------------------------------- */

    struct RunningBuild
    {
        const ActInfo * act;
        const ActiveBuilds::Build * activeBuild = nullptr;
    };

    struct WaitingBuild
    {
        const ActInfo * act;
    };

    struct RunningTransfer
    {
        const ActInfo * act;
        uint64_t done = 0;
        uint64_t expected = 0;
        std::string source;
        std::string destination;
    };

    struct QueuedNode
    {
    };

    struct FailedNode
    {
    };

    struct DoneNode
    {
    };

    using NodeState = std::variant<RunningBuild, WaitingBuild, RunningTransfer, QueuedNode, FailedNode, DoneNode>;

    struct NodeView
    {
        NodeState state = DoneNode{};
        std::vector<std::string> detailLines;
        std::vector<const ActInfo *> buildTransfers;
        bool hasRunning = false;
        bool hasFailed = false;
        size_t visibleParents = 0;

        bool visible() const
        {
            return !std::holds_alternative<DoneNode>(state);
        }

        bool isRunning() const
        {
            return std::holds_alternative<RunningBuild>(state) || std::holds_alternative<RunningTransfer>(state);
        }

        bool isWaiting() const
        {
            return std::holds_alternative<WaitingBuild>(state);
        }

        bool isQueued() const
        {
            return std::holds_alternative<QueuedNode>(state);
        }

        bool isFailed() const
        {
            return std::holds_alternative<FailedNode>(state);
        }

        bool collapsible() const
        {
            return isQueued() && hasRunning;
        }

        std::string_view stemColor() const
        {
            if (isRunning())
                return style::yellowBold;
            else if (isFailed())
                return style::redBold;
            else
                return style::blue;
        }

        std::optional<std::chrono::steady_clock::time_point> startTime() const
        {
            return std::visit(
                overloaded{
                    [](const RunningBuild & running) -> std::optional<std::chrono::steady_clock::time_point> {
                        return running.act->startTime;
                    },
                    [](const WaitingBuild & waiting) -> std::optional<std::chrono::steady_clock::time_point> {
                        return waiting.act->startTime;
                    },
                    [](const RunningTransfer & transfer) -> std::optional<std::chrono::steady_clock::time_point> {
                        return transfer.act->startTime;
                    },
                    [](const auto &) -> std::optional<std::chrono::steady_clock::time_point> { return std::nullopt; },
                },
                state);
        }
    };

    struct Frame
    {
        std::chrono::steady_clock::time_point now;
        std::string_view substituteArrow = style::iconDownload;
        std::vector<NodeView> nodes;
        std::vector<const ActInfo *> nonDagActs;
        size_t activeBuildCount = 0;
        size_t activeSubstituteCount = 0;
        size_t activeCopyCount = 0;
    };

    static const ActiveBuilds::Build * getActiveBuild(const ActiveBuilds & activeBuilds, const ActInfo & act)
    {
        if (!act.drvPath || !act.machineName.empty())
            return nullptr;
        auto entry = activeBuilds.builds.find(*act.drvPath);
        return entry == activeBuilds.builds.end() ? nullptr : &entry->second;
    }

    static Frame collectFrame(
        State & state,
        const DagGraph & dag,
        const ActiveBuilds & activeBuilds,
        std::chrono::steady_clock::time_point now,
        std::chrono::milliseconds & nextWakeup)
    {
        struct ScratchTransfer
        {
            uint64_t done = 0;
            uint64_t expected = 0;
            std::string source;
            std::string destination;
        };

        const size_t nodeCount = dag.nodes.size();
        Frame frame{.now = now};
        frame.nodes.resize(nodeCount);

        std::vector<const ActInfo *> activeAct(nodeCount, nullptr);
        std::vector<ScratchTransfer> transfers(nodeCount);
        std::vector<uint8_t> hasActiveChild(nodeCount, 0);
        const ActInfo * firstActiveCopy = nullptr;

        for (auto & [_, act] : state.activitiesByType[actBuild].its) {
            if (act->visible && act->drvPath) {
                frame.activeBuildCount++;
                if (auto nodeId = dag.find(*act->drvPath))
                    activeAct[*nodeId] = &*act;
            }
        }

        for (auto & [_, act] : state.activitiesByType[actSubstitute].its) {
            if (act->visible && act->storePath) {
                frame.activeSubstituteCount++;
                if (auto nodeId = dag.find(*act->storePath))
                    activeAct[*nodeId] = &*act;
            }
        }

        bool hasStandaloneCopyPath = false;
        {
            auto addTransfer = [&](NodeId nodeId, const ActInfo & copyAct) {
                auto & transfer = transfers[nodeId];
                transfer.done += copyAct.done;
                transfer.expected += copyAct.expected;
                if (transfer.source.empty() && !copyAct.srcStore.empty())
                    transfer.source = copyAct.srcStore;
                if (transfer.destination.empty() && !copyAct.dstStore.empty())
                    transfer.destination = copyAct.dstStore;
            };

            for (auto & [_, act] : state.activitiesByType[actCopyPath].its) {
                if (auto * substituteAct = findAncestor(state, actSubstitute, act->parent);
                    substituteAct && substituteAct->storePath) {
                    if (auto nodeId = dag.find(*substituteAct->storePath))
                        addTransfer(*nodeId, *act);
                } else if (auto * buildAct = findAncestor(state, actBuild, act->parent); buildAct && buildAct->drvPath) {
                    if (auto nodeId = dag.find(*buildAct->drvPath))
                        frame.nodes[*nodeId].buildTransfers.push_back(&*act);
                } else if (act->visible) {
                    hasStandaloneCopyPath = true;
                    if (act->storePath) {
                        if (auto nodeId = dag.find(*act->storePath)) {
                            activeAct[*nodeId] = &*act;
                            frame.activeCopyCount++;
                            if (!firstActiveCopy)
                                firstActiveCopy = &*act;
                            addTransfer(*nodeId, *act);
                        }
                    }
                }
            }
        }

        for (auto & act : state.activities) {
            if (!act.visible || act.type == actBuild || act.type == actSubstitute)
                continue;
            if (act.type == actCopyPath) {
                if (findAncestor(state, actSubstitute, act.parent) || findAncestor(state, actBuild, act.parent))
                    continue;
                if (act.storePath && dag.find(*act.storePath))
                    continue;
            }

            if (auto * buildAct = findAncestor(state, actBuild, act.parent); buildAct && buildAct->drvPath) {
                if (auto nodeId = dag.find(*buildAct->drvPath)) {
                    auto & nodeView = frame.nodes[*nodeId];
                    hasActiveChild[*nodeId] = 1;
                    if (act.type == actCopyPaths && act.expected > 0) {
                        if (!nodeView.detailLines.empty())
                            nodeView.detailLines.back() += fmt(" (%d/%d)", act.done, act.expected);
                        else if (!act.s.empty())
                            nodeView.detailLines.push_back(
                                fmt("%s (%d/%d)", filterANSIEscapes(act.s, true), act.done, act.expected));
                    } else if (!act.s.empty()) {
                        nodeView.detailLines.push_back(filterANSIEscapes(act.s, true));
                    }
                }
                continue;
            }

            if ((act.type == actPostBuildHook || act.type == actBuildWaiting) && act.drvPath) {
                if (auto nodeId = dag.find(*act.drvPath)) {
                    if (act.type == actPostBuildHook)
                        hasActiveChild[*nodeId] = 1;
                    if (!act.s.empty())
                        frame.nodes[*nodeId].detailLines.push_back(filterANSIEscapes(act.s, true));
                    continue;
                }
            }

            if (act.type == actQueryPathInfo && act.storePath) {
                if (auto nodeId = dag.find(*act.storePath)) {
                    if (!act.s.empty())
                        frame.nodes[*nodeId].detailLines.push_back(filterANSIEscapes(act.s, true));
                    continue;
                }
            }

            if (act.type == actCopyPaths && (hasStandaloneCopyPath || act.hasGraph))
                continue;
            if (act.s.empty())
                continue;
            if (act.type != actFileTransfer && act.type != actCopyPath && act.startTime + otherActivityDelay > now) {
                nextWakeup = std::min(
                    nextWakeup,
                    std::chrono::duration_cast<std::chrono::milliseconds>(act.startTime + otherActivityDelay - now));
                continue;
            }
            frame.nonDagActs.push_back(&act);
        }
        std::ranges::sort(frame.nonDagActs, {}, &ActInfo::startTime);

        /* Materialize each node's typed `NodeState` from live activities + terminal state. */
        for (NodeId nodeId = 0; nodeId < nodeCount; ++nodeId) {
            auto & nodeView = frame.nodes[nodeId];
            if (const auto * act = activeAct[nodeId]) {
                if (dag.nodes[nodeId].kind == NodeKind::Build) {
                    const auto * activeBuild = getActiveBuild(activeBuilds, *act);
                    if (activeBuild || !act->phase.empty() || !act->lastLine.empty() || !act->machineName.empty()
                        || hasActiveChild[nodeId] || !nodeView.buildTransfers.empty())
                        nodeView.state = RunningBuild{.act = act, .activeBuild = activeBuild};
                    else
                        nodeView.state = WaitingBuild{.act = act};
                } else {
                    auto & transfer = transfers[nodeId];
                    nodeView.state = RunningTransfer{
                        .act = act,
                        .done = transfer.done,
                        .expected = transfer.expected,
                        .source = std::move(transfer.source),
                        .destination = std::move(transfer.destination),
                    };
                }
            } else {
                switch (dag.nodes[nodeId].terminal) {
                case TerminalState::None:
                    nodeView.state = QueuedNode{};
                    break;
                case TerminalState::Done:
                    nodeView.state = DoneNode{};
                    break;
                case TerminalState::Failed:
                    nodeView.state = FailedNode{};
                    break;
                }
            }
        }

        /* Propagate hasRunning / hasFailed up the visible DAG (idempotent OR, cycle-safe). */
        {
            std::vector<uint8_t> stateMark(nodeCount, 0); // 0=unvisited, 1=visiting, 2=done
            auto propagate = [&](this auto && self, NodeId nodeId) -> void {
                if (stateMark[nodeId] != 0)
                    return;
                stateMark[nodeId] = 1;
                auto & nodeView = frame.nodes[nodeId];
                nodeView.hasRunning = nodeView.isRunning() || nodeView.isWaiting();
                nodeView.hasFailed = nodeView.isFailed();
                for (NodeId child : dag.nodes[nodeId].children) {
                    if (!frame.nodes[child].visible())
                        continue;
                    self(child);
                    nodeView.hasRunning |= frame.nodes[child].hasRunning;
                    nodeView.hasFailed |= frame.nodes[child].hasFailed;
                }
                stateMark[nodeId] = 2;
            };
            for (NodeId nodeId = 0; nodeId < nodeCount; ++nodeId)
                propagate(nodeId);
        }

        for (NodeId nodeId = 0; nodeId < nodeCount; ++nodeId) {
            if (!frame.nodes[nodeId].visible())
                continue;
            for (NodeId child : dag.nodes[nodeId].children) {
                if (frame.nodes[child].visible())
                    frame.nodes[child].visibleParents++;
            }
        }

        /* Pick direction arrow for substitution/copy counts across waiting and summary views. */
        {
            auto builds = getActivityStats(state, actBuilds);
            bool hasBuilds = builds.done || builds.expected || builds.running || builds.failed || frame.activeBuildCount
                             || std::ranges::any_of(
                                 dag.nodes, [](const DagNode & node) { return node.kind == NodeKind::Build; });
            if (!hasBuilds && frame.activeSubstituteCount == 0) {
                if (firstActiveCopy && !firstActiveCopy->srcStore.empty() && !firstActiveCopy->dstStore.empty())
                    frame.substituteArrow = style::transferArrow(firstActiveCopy->srcStore, firstActiveCopy->dstStore);
                else if (!dag.lastCopyArrow.empty())
                    frame.substituteArrow = dag.lastCopyArrow;
            }
        }

        return frame;
    }

    static void
    sortNodes(const DagGraph & dag, const Frame & frame, std::vector<NodeId> & nodeIds, bool buildsFirst = false)
    {
        auto rank = [&](NodeId nodeId) -> int {
            const auto & nodeView = frame.nodes[nodeId];
            if (nodeView.isRunning())
                return 0;
            if (nodeView.hasRunning)
                return 1;
            if (nodeView.isWaiting())
                return 2;
            if (nodeView.hasFailed)
                return 3;
            return 4;
        };
        std::ranges::sort(nodeIds, [&](NodeId left, NodeId right) {
            if (buildsFirst && dag.nodes[left].kind != dag.nodes[right].kind)
                return dag.nodes[left].kind == NodeKind::Build;
            if (int leftRank = rank(left), rightRank = rank(right); leftRank != rightRank)
                return leftRank < rightRank;
            if (auto leftStart = frame.nodes[left].startTime(), rightStart = frame.nodes[right].startTime();
                leftStart && rightStart && *leftStart != *rightStart)
                return *leftStart < *rightStart;
            return dag.nodes[left].name < dag.nodes[right].name;
        });
    }

    static std::vector<NodeId> findVisibleRoots(const DagGraph & dag, const Frame & frame)
    {
        const size_t nodeCount = dag.nodes.size();
        std::vector<NodeId> roots;
        std::vector<uint8_t> reachable(nodeCount, 0);
        std::vector<NodeId> queue;
        size_t queueIndex = 0;

        auto drain = [&] {
            for (; queueIndex < queue.size(); ++queueIndex) {
                for (NodeId child : dag.nodes[queue[queueIndex]].children) {
                    if (frame.nodes[child].visible() && !reachable[child]) {
                        reachable[child] = 1;
                        queue.push_back(child);
                    }
                }
            }
        };

        for (NodeId nodeId = 0; nodeId < nodeCount; ++nodeId) {
            if (frame.nodes[nodeId].visible() && frame.nodes[nodeId].visibleParents == 0) {
                roots.push_back(nodeId);
                reachable[nodeId] = 1;
                queue.push_back(nodeId);
            }
        }
        drain();

        /* Surface any visible cyclic component with no external visible parent. */
        for (NodeId nodeId = 0; nodeId < nodeCount; ++nodeId) {
            if (frame.nodes[nodeId].visible() && !reachable[nodeId]) {
                roots.push_back(nodeId);
                reachable[nodeId] = 1;
                queue.push_back(nodeId);
                drain();
            }
        }

        sortNodes(dag, frame, roots, /*buildsFirst=*/true);
        return roots;
    }

    /* ---------------------------------------------------------------------- */
    /* Stage 3: Pure formatters & flat-tree unfold                            */
    /* ---------------------------------------------------------------------- */

    static std::string formatWaitingSummary(const DagGraph & dag, const Frame & frame, NodeId rootId)
    {
        size_t queuedBuilds = 0, queuedSubstitutes = 0, runningBuilds = 0, runningSubstitutes = 0, failedBuilds = 0,
               failedSubstitutes = 0;
        {
            std::vector<uint8_t> seen(dag.nodes.size(), 0);
            std::vector<NodeId> queue{rootId};
            seen[rootId] = 1;

            for (size_t queueIndex = 0; queueIndex < queue.size(); ++queueIndex) {
                for (NodeId child : dag.nodes[queue[queueIndex]].children) {
                    if (!frame.nodes[child].visible() || seen[child])
                        continue;
                    seen[child] = 1;
                    queue.push_back(child);
                    const bool isBuild = dag.nodes[child].kind == NodeKind::Build;
                    std::visit(
                        overloaded{
                            [&](const RunningBuild &) { runningBuilds++; },
                            [&](const WaitingBuild &) { runningBuilds++; },
                            [&](const RunningTransfer &) { runningSubstitutes++; },
                            [&](const QueuedNode &) { (isBuild ? queuedBuilds : queuedSubstitutes)++; },
                            [&](const FailedNode &) { (isBuild ? failedBuilds : failedSubstitutes)++; },
                            [&](const DoneNode &) {},
                        },
                        frame.nodes[child].state);
                }
            }
        }

        std::vector<std::string> parts;
        auto push = [&](std::string_view color, std::string_view symbol, size_t buildCount, size_t substituteCount) {
            if (buildCount || substituteCount)
                parts.push_back(formatCountGroup({
                    .color = color,
                    .symbol = symbol,
                    .substituteArrow = frame.substituteArrow,
                    .builds = buildCount ? std::optional<uint64_t>{buildCount} : std::nullopt,
                    .substitutes = substituteCount ? std::optional<uint64_t>{substituteCount} : std::nullopt,
                }));
        };
        push(style::blue, style::iconQueued, queuedBuilds, queuedSubstitutes);
        push(style::yellow, style::iconRunning, runningBuilds, runningSubstitutes);
        push(style::redBold, style::iconFailed, failedBuilds, failedSubstitutes);
        return parts.empty() ? "" : (ANSI_FAINT " waiting for " ANSI_NORMAL + concatStringsSep(" ", parts));
    }

    static std::string formatNodeRef(const DagNode & node, const NodeView & nodeView)
    {
        std::string_view color = nodeView.isRunning()  ? style::yellowBold
                                 : nodeView.isFailed() ? style::redBold
                                 : !nodeView.visible() ? style::green
                                                       : style::blue;
        return fmt("%s%s %s" ANSI_NORMAL, color, style::iconRef, node.name);
    }

    static std::string formatNodeHeader(
        const DagNode & node,
        const NodeView & nodeView,
        std::chrono::steady_clock::time_point now,
        std::string_view waitingSuffix)
    {
        std::string badge = nodeView.visibleParents > 1
                                ? fmt(" " ANSI_FAINT "%s%d" ANSI_NORMAL, style::iconInRef, nodeView.visibleParents - 1)
                                : "";

        return std::visit(
            overloaded{
                [&](const RunningBuild & running) {
                    const auto & act = *running.act;
                    std::string line = fmt("%s%s %s" ANSI_NORMAL, style::yellowBold, style::iconRunning, node.name);
                    if (!act.machineName.empty())
                        line += " on " + style::formatUri(act.machineName);
                    if (!act.phase.empty())
                        line += fmt(" " ANSI_BOLD "(%s)" ANSI_NORMAL, act.phase);
                    line += badge;
                    if (running.activeBuild) {
                        auto stats = renderActiveBuildStats(*running.activeBuild);
                        if (auto program = getLatestProgram(*running.activeBuild))
                            stats.push_back(*program);
                        if (!stats.empty())
                            line += " " ANSI_FAINT "(" + concatStringsSep(", ", stats) + ")" ANSI_NORMAL;
                        line += formatElapsed(
                            std::chrono::system_clock::now()
                            - std::chrono::system_clock::from_time_t(running.activeBuild->info.startTime));
                    } else {
                        line += formatElapsed(now - act.startTime);
                    }
                    return line;
                },
                [&](const WaitingBuild & waiting) {
                    std::string line = fmt("%s%s %s" ANSI_NORMAL, style::blue, style::iconQueued, node.name) + badge;
                    line += waitingSuffix;
                    line += formatElapsed(now - waiting.act->startTime);
                    return line;
                },
                [&](const RunningTransfer & transfer) {
                    return formatTransfer({
                        .color = style::yellowBold,
                        .name = node.name,
                        .source = !transfer.source.empty() ? transfer.source : node.sourceStore,
                        .destination = !transfer.destination.empty() ? transfer.destination : node.destinationStore,
                        .fallbackHost = node.host,
                        .done = transfer.done,
                        .expected = transfer.expected,
                        .badge = badge,
                        .elapsed = now - transfer.act->startTime,
                    });
                },
                [&](const QueuedNode &) {
                    std::string_view icon =
                        node.kind == NodeKind::Build ? style::iconQueued
                        : (!node.sourceStore.empty() && !node.destinationStore.empty())
                            ? style::transferArrow(node.sourceStore, node.destinationStore)
                            : style::iconDownload;
                    std::string line = fmt("%s%s %s" ANSI_NORMAL, style::blue, icon, node.name) + badge;
                    line += waitingSuffix;
                    return line;
                },
                [&](const FailedNode &) {
                    return fmt("%s%s %s failed" ANSI_NORMAL, style::redBold, style::iconFailed, node.name) + badge;
                },
                [&](const DoneNode &) {
                    return fmt("%s%s %s" ANSI_NORMAL, style::green, style::iconDone, node.name);
                },
            },
            nodeView.state);
    }

    /**
     * Unfold the visible DAG from `roots` into a flat preorder `TreeItem` forest
     * where each item's `descendantCount` is its exact subtree height minus 1.
     */
    static std::vector<TreeItem> buildDisplayTree(
        const DagGraph & dag, const Frame & frame, std::span<const NodeId> roots, bool showBuildLogPreview)
    {
        std::vector<TreeItem> items;
        std::vector<uint8_t> expanded(dag.nodes.size(), 0);

        auto emit = [&](this auto && self, NodeId nodeId) -> void {
            const auto & nodeView = frame.nodes[nodeId];
            const bool isRef = std::exchange(expanded[nodeId], 1) != 0;
            const std::string_view stemColor = nodeView.stemColor();

            const size_t itemIndex = items.size();
            items.push_back(TreeItem{
                .payload = TreeNodeItem{.nodeId = nodeId, .isRef = isRef, .collapsible = nodeView.collapsible()},
            });
            if (isRef)
                return;

            for (const auto & detailLine : nodeView.detailLines)
                items.push_back(TreeItem{.payload = TreeDetailItem{.stemColor = stemColor, .text = detailLine}});

            if (const auto * running = std::get_if<RunningBuild>(&nodeView.state);
                running && showBuildLogPreview && !running->act->lastLine.empty())
                items.push_back(TreeItem{
                    .payload = TreeDetailItem{.stemColor = stemColor, .text = running->act->lastLine},
                });

            for (const auto * copyAct : nodeView.buildTransfers) {
                items.push_back(TreeItem{
                    .payload = TreeTransferItem{
                        .stemColor = stemColor,
                        .text = formatTransfer({
                            .color = stemColor,
                            .name =
                                copyAct->storePath ? storePathToName(*copyAct->storePath) : std::string_view{copyAct->s},
                            .source = copyAct->srcStore,
                            .destination = copyAct->dstStore,
                            .done = copyAct->done,
                            .expected = copyAct->expected,
                        }),
                    },
                });
            }

            std::vector<NodeId> children;
            for (NodeId child : dag.nodes[nodeId].children)
                if (frame.nodes[child].visible())
                    children.push_back(child);
            sortNodes(dag, frame, children);
            for (NodeId child : children)
                self(child);

            items[itemIndex].descendantCount = items.size() - 1 - itemIndex;
        };

        for (NodeId root : roots)
            emit(root);
        return items;
    }

    static std::vector<std::string> formatFooterLines(const Frame & frame)
    {
        std::vector<std::string> footerLines;
        for (const auto * act : frame.nonDagActs) {
            if (act->type == actCopyPath && act->storePath && !act->srcStore.empty() && !act->dstStore.empty()) {
                footerLines.push_back(formatTransfer({
                    .color = style::yellowBold,
                    .name = storePathToName(*act->storePath),
                    .source = act->srcStore,
                    .destination = act->dstStore,
                    .done = act->done,
                    .expected = act->expected,
                    .elapsed = frame.now - act->startTime,
                }));
            } else {
                auto [iconColor, iconGlyph] = style::activityIcon(act->type, act->activityName);
                footerLines.push_back(fmt(
                    "%s%s" ANSI_NORMAL " %s%s%s",
                    iconColor,
                    iconGlyph,
                    act->s,
                    act->expected ? " " + renderColoredSizes(act->done, act->expected, true) : "",
                    formatElapsed(frame.now - act->startTime)));
            }
        }
        return footerLines;
    }

    static std::vector<std::string> formatSummary(State & state, const DagGraph & dag, const Frame & frame)
    {
        const std::string dotSeparator = fmt(" " ANSI_FAINT "%s" ANSI_NORMAL " ", style::middleDot);
        std::vector<std::string> parts;

        /* Builds and substitutions / copies. */
        {
            auto builds = getActivityStats(state, actBuilds);
            auto copyPaths = getActivityStats(state, actCopyPaths);

            uint64_t expectedBuilds = std::max<uint64_t>(
                builds.expected,
                std::ranges::count_if(dag.nodes, [](const DagNode & node) { return node.kind == NodeKind::Build; }));
            uint64_t runningBuilds = std::max<uint64_t>(builds.running, frame.activeBuildCount);
            bool hasBuilds = builds.done || expectedBuilds || runningBuilds || builds.failed;

            uint64_t expectedSubstitutes = std::max<uint64_t>(copyPaths.expected, dag.expectedSubstitutes);
            uint64_t runningSubstitutes =
                std::max<uint64_t>({copyPaths.running, frame.activeSubstituteCount, frame.activeCopyCount});
            bool hasSubstitutes = copyPaths.done || expectedSubstitutes || runningSubstitutes || copyPaths.failed;

            if (hasBuilds || hasSubstitutes) {
                uint64_t queuedBuilds = expectedBuilds > builds.done + runningBuilds + builds.failed
                                            ? expectedBuilds - builds.done - runningBuilds - builds.failed
                                            : 0;
                uint64_t queuedSubstitutes =
                    expectedSubstitutes > copyPaths.done + runningSubstitutes + copyPaths.failed
                        ? expectedSubstitutes - copyPaths.done - runningSubstitutes - copyPaths.failed
                        : 0;

                auto maybe = [](bool show, uint64_t value) -> std::optional<uint64_t> {
                    return show ? std::optional<uint64_t>{value} : std::nullopt;
                };

                std::vector<std::string> groups{
                    formatCountGroup({
                        .color = style::blue,
                        .symbol = style::iconQueued,
                        .substituteArrow = frame.substituteArrow,
                        .builds = maybe(hasBuilds, queuedBuilds),
                        .substitutes = maybe(hasSubstitutes, queuedSubstitutes),
                    }),
                    formatCountGroup({
                        .color = (runningBuilds || runningSubstitutes) ? style::yellowBold : style::yellow,
                        .symbol = style::iconRunning,
                        .substituteArrow = frame.substituteArrow,
                        .builds = maybe(hasBuilds, runningBuilds),
                        .substitutes = maybe(hasSubstitutes, runningSubstitutes),
                    }),
                    formatCountGroup({
                        .color = (builds.done || copyPaths.done) ? style::greenBold : style::green,
                        .symbol = style::iconDone,
                        .substituteArrow = frame.substituteArrow,
                        .builds = maybe(hasBuilds, builds.done),
                        .substitutes = maybe(hasSubstitutes, copyPaths.done),
                    }),
                };
                if (builds.failed || copyPaths.failed)
                    groups.push_back(formatCountGroup({
                        .color = style::redBold,
                        .symbol = style::iconFailed,
                        .substituteArrow = frame.substituteArrow,
                        .builds = maybe(builds.failed > 0, builds.failed),
                        .substitutes = maybe(copyPaths.failed > 0, copyPaths.failed),
                    }));
                parts.push_back(concatStringsSep(dotSeparator, groups));
            }
        }

        /* Transfer bytes (downloads or store copies). */
        {
            auto downloadBytes = getActivityStats(state, actFileTransfer);
            auto copyBytes = getActivityStats(state, actCopyPath);
            bool downloadActive =
                downloadBytes.done < downloadBytes.expected || !state.activitiesByType[actFileTransfer].its.empty();
            bool copyActive = copyBytes.done < copyBytes.expected || !state.activitiesByType[actCopyPath].its.empty();

            auto addTransfer = [&](std::string_view arrow, uint64_t done, uint64_t expected, bool active) {
                parts.push_back(fmt(
                    "%s%s" ANSI_NORMAL " %s",
                    active ? style::yellowBold : style::greenBold,
                    arrow,
                    renderColoredSizes(done, expected, active)));
            };

            if ((downloadBytes.done || downloadBytes.expected) && (downloadActive || !copyActive)) {
                addTransfer(style::iconDownload, downloadBytes.done, downloadBytes.expected, downloadActive);
            } else if (copyBytes.done || copyBytes.expected) {
                std::string_view arrow = !dag.lastCopyArrow.empty() ? dag.lastCopyArrow : style::iconDownload;
                for (auto & [_, act] : state.activitiesByType[actCopyPath].its) {
                    if (!act->srcStore.empty() && !act->dstStore.empty()) {
                        arrow = style::transferArrow(act->srcStore, act->dstStore);
                        break;
                    }
                }
                addTransfer(arrow, copyBytes.done, copyBytes.expected, copyActive);
            }
        }

        /* Path verification. */
        if (auto verify = getActivityStats(state, actVerifyPaths); verify.done || verify.expected) {
            std::vector<std::string> verifyParts{
                fmt("%s%d/%d" ANSI_NORMAL " verified", style::cyan, verify.done, verify.expected),
            };
            if (state.corruptedPaths)
                verifyParts.push_back(fmt("%s%d" ANSI_NORMAL " corrupted", style::redBold, state.corruptedPaths));
            if (state.untrustedPaths)
                verifyParts.push_back(fmt("%s%d" ANSI_NORMAL " untrusted", style::redBold, state.untrustedPaths));
            parts.push_back(concatStringsSep(dotSeparator, verifyParts));
        }

        /* Store optimisation. */
        if (auto optimise = getActivityStats(state, actOptimiseStore); optimise.done || optimise.expected) {
            parts.push_back(fmt(
                "%s%d/%d" ANSI_NORMAL " optimised%s%s%s" ANSI_NORMAL " freed",
                style::cyan,
                optimise.done,
                optimise.expected,
                dotSeparator,
                style::greenBold,
                renderSize(state.bytesLinked)));
        }

        /* Garbage collection. */
        for (auto & [_, act] : state.activitiesByType[actStringly].its) {
            if (!act->gc || !act->gc->haveProgress)
                continue;
            auto & gc = *act->gc;
            if (gc.dryRun)
                parts.push_back(fmt(
                    "%s%d" ANSI_NORMAL " alive%s%s%d" ANSI_NORMAL " dead",
                    style::cyan,
                    gc.alive,
                    dotSeparator,
                    style::yellowBold,
                    gc.deleted));
            else
                parts.push_back(fmt(
                    "%s%d" ANSI_NORMAL " alive%s%s%d" ANSI_NORMAL " deleted%s%s%s" ANSI_NORMAL " freed",
                    style::cyan,
                    gc.alive,
                    dotSeparator,
                    style::yellowBold,
                    gc.deleted,
                    dotSeparator,
                    style::greenBold,
                    renderSize(gc.bytesFreed)));
        }

        return parts;
    }

    /* ---------------------------------------------------------------------- */
    /* Stage 5: Imperative frame assembly                                     */
    /* ---------------------------------------------------------------------- */

    std::vector<std::string> renderSections(
        State & state,
        std::chrono::steady_clock::time_point now,
        std::chrono::milliseconds & nextWakeup,
        size_t maxLines) override
    {
        if (maxLines == 0)
            return {};

        auto activeBuilds(activeBuilds_.lock());
        auto dag(dag_.lock());

        auto frame = collectFrame(state, *dag, *activeBuilds, now, nextWakeup);
        auto roots = findVisibleRoots(*dag, frame);
        auto summaryParts = formatSummary(state, *dag, frame);
        auto footerLines = formatFooterLines(frame);

        if (roots.empty() && footerLines.empty() && summaryParts.empty())
            return {};

        size_t bodyBudget = maxLines > 1 ? maxLines - 1 : 0;
        size_t treeBudget = bodyBudget;
        if (!footerLines.empty() && bodyBudget > 0)
            treeBudget -= roots.empty() ? std::min(footerLines.size(), bodyBudget) : (bodyBudget > 1 ? 1 : 0);

        std::vector<std::string> lines;
        if (!roots.empty() && treeBudget > 0) {
            auto tree = buildDisplayTree(*dag, frame, roots, !printBuildLogs);
            auto formatNode = [&](NodeId nodeId, bool isRef, bool showWaiting) {
                if (isRef)
                    return formatNodeRef(dag->nodes[nodeId], frame.nodes[nodeId]);
                std::string waitingSuffix = showWaiting ? formatWaitingSummary(*dag, frame, nodeId) : "";
                return formatNodeHeader(dag->nodes[nodeId], frame.nodes[nodeId], frame.now, waitingSuffix);
            };
            lines = renderTree(tree, treeBudget, formatNode);
        }

        if (!footerLines.empty() && lines.size() < bodyBudget) {
            size_t limit = roots.empty() ? std::min(footerLines.size(), bodyBudget - lines.size()) : 1;
            for (size_t index = 0; index < limit; ++index) {
                if (index + 1 == limit && footerLines.size() > limit) {
                    lines.push_back(
                        fmt(ANSI_FAINT "%s and %d more" ANSI_NORMAL, style::ellipsis, footerLines.size() - index));
                    break;
                }
                lines.push_back(footerLines[index]);
            }
        }

        auto totalElapsed = now - startTime;
        if (summaryParts.empty() || totalElapsed >= std::chrono::seconds(1))
            summaryParts.push_back(
                fmt(ANSI_BOLD "%s %s" ANSI_NORMAL, style::iconElapsed, renderDuration(totalElapsed)));
        lines.push_back(fmt(
            ANSI_BOLD "%s" ANSI_NORMAL " %s",
            style::iconSummary,
            concatStringsSep(fmt(" " ANSI_FAINT "%s" ANSI_NORMAL " ", style::boxLightVertical), summaryParts)));

        if (!state.activities.empty())
            nextWakeup = std::min(nextWakeup, std::chrono::milliseconds(1000));

        return lines;
    }
};

} // namespace

std::unique_ptr<Logger> makeProgressBar()
{
    auto logger = std::make_unique<ProgressBar>(isTTY());
    logger->start();
    return logger;
}

std::unique_ptr<Logger> makeProgressIndicator()
{
    auto logger = std::make_unique<ProgressIndicator>(isTTY());
    logger->start();
    logger->startInput();
    logger->startActiveBuildsThread();
    return logger;
}

std::unique_ptr<Logger> makeTreeProgressIndicator()
{
    auto logger = std::make_unique<TreeProgressIndicator>(isTTY());
    logger->start();
    logger->startInput();
    logger->startActiveBuildsThread();
    logger->startDagThread();
    return logger;
}

void setProgressBarStore(ref<Store> store)
{
    *progressBarStore->lock() = store.get_ptr();
}

void notifyProgressBarMissing(ref<Store> store, const MissingPaths & missing)
{
    std::function<void()> onNotify;
    {
        auto missingState(progressBarMissing->lock());
        missingState->store = store.get_ptr();
        missingState->willBuild.reserve(missingState->willBuild.size() + missing.willBuild.size());
        for (const auto & path : missing.willBuild)
            missingState->willBuild.push_back(store->printStorePath(path));
        missingState->willSubstitute.reserve(missingState->willSubstitute.size() + missing.willSubstitute.size());
        for (const auto & path : missing.willSubstitute)
            missingState->willSubstitute.push_back(store->printStorePath(path));
        missingState->expectedSubstitutes += missing.willSubstitute.size();
        onNotify = missingState->onNotify;
    }
    if (onNotify)
        onNotify();
}

} // namespace nix
