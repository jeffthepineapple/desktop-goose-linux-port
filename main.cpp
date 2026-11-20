#include <gtk/gtk.h>
#include <glib-unix.h>
#include <fcntl.h>
#include <cerrno>
#include <iostream>
#include <poll.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>
#include "app_actions.h"
#include "cli_registry.h"
#include "cli_shell.h"
#include "cli_visuals.h"
#include "command_socket.h"
#include "ui.h"
#include "world.h"
#include "cosmetics.h"
#include "config.h"
#include "cursor_backend.h"
#include "overlay_mode.h"

static std::string g_initialGooseName;
static std::string g_startupError;
static int g_readyFd = -1;

static void ReportStartup(std::string_view message) {
    if (g_readyFd < 0) return;
    message = message.substr(0, 1024);
    while (write(g_readyFd, message.data(), message.size()) < 0 && errno == EINTR) {}
    close(g_readyFd);
    g_readyFd = -1;
}

static void FailStartup(GtkApplication* app, std::string_view error) {
    g_startupError = error;
    ReportStartup(error);
    g_application_quit(G_APPLICATION(app));
}

static void on_activate(GtkApplication* app) {
    static bool initialized = false;
    AppActions_SetApplication(app);

    if (initialized) return;

    Config_InitRegistry();
    Cosmetics_Initialize();
    g_geese.reserve(8);
    std::string error;
    if (!setup_overlay_window(app, error)) {
        FailStartup(app, error);
        return;
    }
    if (Overlay_GetMode() != OverlayMode::GnomeXWayland) {
        g_backendManager.Init();
    }

    if (!CommandSocket_StartServer(AppActions_HandleCommand, &error)) {
        FailStartup(app, error.empty() ? "Could not start the command socket." : error);
        return;
    }
    if (!g_initialGooseName.empty()) {
        AppActions_SpawnGoose(g_initialGooseName);
    } else {
        AppActions_EnsureInitialGoose();
    }
    initialized = true;
    ReportStartup("ok");
}

static int HandleHelpCommand(const std::string& topic) {
    if (topic.empty()) {
        Cli_PrintHelp();
        return 0;
    }
    if (topic == "all") {
        Cli_PrintHelpAll();
        return 0;
    }
    if (Cli_PrintHelpTopic(topic)) return 0;
    Cli_PrintNotice(false, "No help for '" + topic + "'. Run CppGoose help.");
    return 1;
}

static bool IsRunning() {
    std::string response;
    return CommandSocket_Send({"status"}, &response, nullptr);
}

static int WaitForDaemonReady(int fd) {
    constexpr int timeoutMs = 15000;
    const gint64 deadline = g_get_monotonic_time() + timeoutMs * G_TIME_SPAN_MILLISECOND;
    pollfd ready{fd, POLLIN, 0};
    char message[1024];
    ssize_t size = 0;
    bool timedOut = false;
    while (true) {
        const gint64 remaining = deadline - g_get_monotonic_time();
        if (remaining <= 0) {
            timedOut = true;
            break;
        }
        const int result = poll(&ready, 1, (remaining + 999) / 1000);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) {
            timedOut = result == 0;
            break;
        }
        size = read(fd, message, sizeof(message));
        if (size < 0 && errno == EINTR) continue;
        break;
    }
    close(fd);
    if (size > 0) {
        const std::string reply(message, static_cast<size_t>(size));
        const bool started = reply == "ok";
        Cli_PrintNotice(started, started ? "Desktop Goose started in the background" : reply);
        return started ? 0 : 1;
    }
    Cli_PrintNotice(false, timedOut ? "Desktop Goose did not finish starting in time."
        : "Desktop Goose exited during startup. Run 'CppGoose spawn --foreground' for details.");
    return 1;
}

static int DaemonizeProcess() {
    int readyPipe[2];
    if (pipe2(readyPipe, O_CLOEXEC) < 0) {
        Cli_PrintNotice(false, "Could not create the daemon startup pipe");
        return 1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(readyPipe[0]);
        close(readyPipe[1]);
        Cli_PrintNotice(false, "Could not start the background process");
        return 1;
    }

    if (pid > 0) {
        close(readyPipe[1]);
        return WaitForDaemonReady(readyPipe[0]);
    }
    close(readyPipe[0]);
    g_readyFd = readyPipe[1];

    if (setsid() < 0) _exit(1);
    signal(SIGHUP, SIG_IGN); // suppress SIGHUP during second fork; overridden after exec

    pid = fork();
    if (pid < 0) _exit(1);
    if (pid > 0) _exit(0);

    if (chdir("/") != 0) {
        // Keep going even if the cwd cannot be changed.
    }

    const int devNull = open("/dev/null", O_RDWR);
    if (devNull >= 0) {
        dup2(devNull, STDIN_FILENO);
        dup2(devNull, STDOUT_FILENO);
        dup2(devNull, STDERR_FILENO);
        if (devNull > STDERR_FILENO) close(devNull);
    }

    return -1;
}

static int HandleCliCommand(int argc, char** argv, int* appArgc) {
    if (argc <= 1) {
        if (IsRunning()) {
            return Cli_RunShell();
        }
        return DaemonizeProcess();
    }

    const std::string command = argv[1];
    if (command == "--foreground") {
        *appArgc = 1;
        return -1;
    }

    if (command == "--help" || command == "-h" || command == "help") {
        return HandleHelpCommand(argc > 2 ? argv[2] : "");
    }

    if (command == "shell") {
        return Cli_RunShell();
    }

    if (!Cli_IsControlCommand(command)) {
        const std::string suggestion = Cli_Suggest(command);
        Cli_PrintNotice(false, "Unknown command '" + command + "'." +
                        (suggestion.empty() ? " Run CppGoose help."
                                            : " Did you mean '" + suggestion + "'?"));
        return 1;
    }

    if (command == "spawn") {
        bool foreground = false;
        std::string requestedName;

        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--foreground") {
                foreground = true;
            } else if (requestedName.empty()) {
                requestedName = arg;
            } else {
                Cli_PrintNotice(false, "Usage: CppGoose spawn [name] [--foreground]");
                return 1;
            }
        }

        g_initialGooseName = requestedName;

        if (IsRunning()) {
            // Daemon is already up: add another goose, regardless of --foreground.
            std::vector<std::string> args = {"spawn"};
            if (!requestedName.empty()) args.push_back(requestedName);
            std::string response;
            std::string error;
            if (!CommandSocket_Send(args, &response, &error)) {
                Cli_PrintNotice(false, error);
                return 1;
            }
            return Cli_PrintResponse(args, response);
        }

        if (foreground) {
            *appArgc = 1;
            return -1;
        }

        // First goose: start the daemon, which spawns the requested goose.
        return DaemonizeProcess();
    }

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

    if (!IsRunning()) {
        if (!Cli_WorksOffline(args)) {
            Cli_PrintNotice(false,
                            "Desktop Goose is not running. Start it with 'CppGoose spawn'.");
            return 1;
        }
        Config_InitRegistry();
        if (command == "skins") Cosmetics_Initialize();
        return Cli_PrintResponse(args, AppActions_HandleCommand(args));
    }

    std::string response;
    std::string error;
    if (!CommandSocket_Send(args, &response, &error)) {
        Cli_PrintNotice(false, error);
        return 1;
    }

    return Cli_PrintResponse(args, response);
}

int main(int argc, char** argv) {
    char* runArgv[] = { argv[0], nullptr };
    int runArgc = 1;

    const int cliStatus = HandleCliCommand(argc, argv, &runArgc);
    if (cliStatus >= 0) return cliStatus;

    GtkApplication* app = gtk_application_new("com.goose.wayland", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);

    auto quit_cb = [](gpointer data) -> gboolean {
        GtkApplication* a = GTK_APPLICATION(data);
        AppActions_ClearGeese();
        GList* wins = g_list_copy(gtk_application_get_windows(a));
        for (GList* l = wins; l; l = l->next)
            gtk_window_destroy(GTK_WINDOW(l->data));
        g_list_free(wins);
        g_application_quit(G_APPLICATION(data));
        return G_SOURCE_REMOVE;
    };
    for (int sig : { SIGTERM, SIGHUP, SIGINT })
        g_unix_signal_add(sig, quit_cb, app);

    int status = g_application_run(G_APPLICATION(app), runArgc, runArgv);
    CommandSocket_StopServer();
    g_object_unref(app);
    if (!g_startupError.empty()) {
        Cli_PrintNotice(false, g_startupError);
        return 1;
    }
    return status;
}
