#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define SERVICE_LABEL "com.local.iscroll"

static CFMachPortRef g_event_tap = NULL;
static bool g_stop_clean = false;

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

static int64_t safe_negate_i32_field(int64_t v) {
    if (v <= INT32_MIN) {
        return INT32_MAX;
    }
    if (v > INT32_MAX) {
        return -INT32_MAX;
    }
    return -v;
}

static CGEventRef scroll_callback(
    CGEventTapProxy proxy,
    CGEventType type,
    CGEventRef event,
    void *user_info
) {
    (void)proxy;
    (void)user_info;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (g_event_tap == NULL || !CFMachPortIsValid(g_event_tap)) {
            CFRunLoopStop(CFRunLoopGetCurrent());
            return NULL;
        }
        if (!AXIsProcessTrusted()) {
            g_stop_clean = true;
            CFRunLoopStop(CFRunLoopGetCurrent());
            return NULL;
        }
        CGEventTapEnable(g_event_tap, true);
        if (!CGEventTapIsEnabled(g_event_tap)) {
            CFRunLoopStop(CFRunLoopGetCurrent());
        }
        return NULL;
    }

    if (type != kCGEventScrollWheel) {
        return event;
    }

    /*
     * Trackpad gestures always set a non-zero scrollPhase or momentumPhase.
     * Standard notched mouse wheels (isContinuous == 0) AND software smooth-
     * scrolling drivers like Logi Options+ (isContinuous == 1) emit events
     * with both phases == 0.
     *
     * TODO: Support Apple Magic Mouse. It emits continuous scroll events with
     * trackpad-like scroll/momentum phases, so distinguishing it from the
     * built-in trackpad will require matching the source HID device.
     */
    int64_t scroll_phase = CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase);
    int64_t momentum_phase = CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase);
    if (scroll_phase != 0 || momentum_phase != 0) {
        return event;
    }

    /*
     * Read all vertical delta representations before writing any of them.
     * Write order: DeltaAxis1 -> PointDeltaAxis1 -> FixedPtDeltaAxis1 (last)
     * so high-precision fractional smooth-scroll deltas are preserved.
     * Horizontal scroll (Axis2) is intentionally left untouched.
     */
    int64_t delta = CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1);
    int64_t point_delta = CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1);
    double fixed_delta = CGEventGetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1);

    if (delta == 0 && point_delta == 0 && fixed_delta == 0.0) {
        return event;
    }

    CGEventSetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1, safe_negate_i32_field(delta));
    CGEventSetIntegerValueField(
        event,
        kCGScrollWheelEventPointDeltaAxis1,
        safe_negate_i32_field(point_delta)
    );
    CGEventSetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1, -fixed_delta);

    return event;
}

static bool get_exe_path(char *out, size_t out_size) {
    char raw_buf[PATH_MAX];
    char *raw = raw_buf;
    uint32_t raw_size = (uint32_t)sizeof(raw_buf);
    bool heap_alloc = false;

    if (_NSGetExecutablePath(raw, &raw_size) != 0) {
        raw = malloc(raw_size);
        if (raw == NULL) {
            return false;
        }
        heap_alloc = true;
        if (_NSGetExecutablePath(raw, &raw_size) != 0) {
            free(raw);
            return false;
        }
    }

    char resolved[PATH_MAX];
    char *ok = realpath(raw, resolved);
    if (heap_alloc) {
        free(raw);
    }
    if (ok == NULL) {
        return false;
    }

    size_t len = strlen(resolved);
    if (len >= out_size) {
        return false;
    }
    memcpy(out, resolved, len + 1);
    return true;
}

static bool get_plist_path(char *out, size_t out_size) {
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return false;
    }
    int n = snprintf(
        out,
        out_size,
        "%s/Library/LaunchAgents/%s.plist",
        home,
        SERVICE_LABEL
    );
    return n > 0 && (size_t)n < out_size;
}

static bool ensure_dir(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    return mkdir(path, 0755) == 0;
}

static bool ensure_launch_agents_dir(void) {
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return false;
    }

    char dir[PATH_MAX];
    int n = snprintf(dir, sizeof(dir), "%s/Library", home);
    if (n <= 0 || (size_t)n >= sizeof(dir) || !ensure_dir(dir)) {
        return false;
    }

    n = snprintf(dir, sizeof(dir), "%s/Library/LaunchAgents", home);
    if (n <= 0 || (size_t)n >= sizeof(dir) || !ensure_dir(dir)) {
        return false;
    }

    return true;
}

static int run_launchctl(char *const argv[], bool quiet, char *out_buf, size_t out_cap) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return -1;
    }

    int pipe_fds[2] = {-1, -1};
    if (out_buf != NULL && out_cap > 0) {
        out_buf[0] = '\0';
        if (pipe(pipe_fds) != 0) {
            posix_spawn_file_actions_destroy(&actions);
            return -1;
        }
        posix_spawn_file_actions_addclose(&actions, pipe_fds[0]);
        posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&actions, pipe_fds[1]);
        if (quiet) {
            posix_spawn_file_actions_addopen(
                &actions,
                STDERR_FILENO,
                "/dev/null",
                O_WRONLY,
                0
            );
        }
    } else if (quiet) {
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }

    pid_t pid = 0;
    int rc = posix_spawn(&pid, "/bin/launchctl", &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);

    if (pipe_fds[1] >= 0) {
        close(pipe_fds[1]);
    }

    if (rc != 0) {
        if (pipe_fds[0] >= 0) {
            close(pipe_fds[0]);
        }
        return -1;
    }

    if (pipe_fds[0] >= 0) {
        size_t total = 0;
        while (total + 1 < out_cap) {
            ssize_t n = read(pipe_fds[0], out_buf + total, out_cap - 1 - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (n == 0) {
                break;
            }
            total += (size_t)n;
        }
        out_buf[total] = '\0';
        /* Drain any remaining bytes so the child never blocks on a full pipe. */
        char drain[256];
        while (read(pipe_fds[0], drain, sizeof(drain)) > 0) {
        }
        close(pipe_fds[0]);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

typedef enum {
    SERVICE_UNLOADED = 0,
    SERVICE_LOADED_STOPPED = 1,
    SERVICE_RUNNING = 2,
} ServiceState;

static ServiceState get_service_state(int *pid_out) {
    if (pid_out != NULL) {
        *pid_out = -1;
    }

    char target[128];
    int n = snprintf(target, sizeof(target), "gui/%u/%s", (unsigned)getuid(), SERVICE_LABEL);
    if (n <= 0 || (size_t)n >= sizeof(target)) {
        return SERVICE_UNLOADED;
    }

    char output[8192];
    char *const argv[] = {"launchctl", "print", target, NULL};
    if (run_launchctl(argv, true, output, sizeof(output)) != 0) {
        return SERVICE_UNLOADED;
    }

    const char *pid_line = strstr(output, "\tpid = ");
    if (pid_line != NULL && pid_out != NULL) {
        long p = strtol(pid_line + strlen("\tpid = "), NULL, 10);
        if (p > 0 && p <= INT_MAX) {
            *pid_out = (int)p;
        }
    }

    if (strstr(output, "state = running") != NULL) {
        return SERVICE_RUNNING;
    }
    return SERVICE_LOADED_STOPPED;
}

static bool bootout_and_wait(void) {
    char target[128];
    int n = snprintf(target, sizeof(target), "gui/%u/%s", (unsigned)getuid(), SERVICE_LABEL);
    if (n <= 0 || (size_t)n >= sizeof(target)) {
        return false;
    }

    char *const argv[] = {"launchctl", "bootout", target, NULL};
    run_launchctl(argv, true, NULL, 0);

    /* launchctl bootout can finish asynchronously; wait up to 2s for teardown. */
    for (int i = 0; i < 40; i++) {
        if (get_service_state(NULL) == SERVICE_UNLOADED) {
            return true;
        }
        sleep_ms(50);
    }
    return get_service_state(NULL) == SERVICE_UNLOADED;
}

static bool write_xml_escaped(FILE *f, const char *s) {
    for (const char *p = s; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20) {
            return false;
        }
        const char *esc = NULL;
        switch (c) {
            case '&': esc = "&amp;"; break;
            case '<': esc = "&lt;"; break;
            case '>': esc = "&gt;"; break;
            case '"': esc = "&quot;"; break;
            case '\'': esc = "&apos;"; break;
            default: break;
        }
        if (esc != NULL) {
            if (fputs(esc, f) == EOF) {
                return false;
            }
        } else {
            if (fputc(c, f) == EOF) {
                return false;
            }
        }
    }
    return true;
}

static bool write_plist_atomic(const char *plist_path, const char *exe_path) {
    if (!ensure_launch_agents_dir()) {
        fprintf(stderr, "error: could not create ~/Library/LaunchAgents\n");
        return false;
    }

    const char *home = getenv("HOME");
    char tmp_path[PATH_MAX];
    int n = snprintf(
        tmp_path,
        sizeof(tmp_path),
        "%s/Library/LaunchAgents/.%s.plist.XXXXXX",
        home,
        SERVICE_LABEL
    );
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        fprintf(stderr, "error: plist path too long\n");
        return false;
    }

    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        perror("mkstemp");
        return false;
    }

    FILE *f = fdopen(fd, "w");
    if (f == NULL) {
        int saved_err = errno;
        close(fd);
        unlink(tmp_path);
        errno = saved_err;
        perror("fdopen");
        return false;
    }

    bool ok = fprintf(
        f,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "    <key>Label</key>\n"
        "    <string>%s</string>\n"
        "    <key>ProgramArguments</key>\n"
        "    <array>\n"
        "        <string>",
        SERVICE_LABEL
    ) > 0;

    if (ok) {
        ok = write_xml_escaped(f, exe_path);
    }

    if (ok) {
        ok = fprintf(
            f,
            "</string>\n"
            "        <string>run</string>\n"
            "    </array>\n"
            "    <key>LimitLoadToSessionType</key>\n"
            "    <string>Aqua</string>\n"
            "    <key>RunAtLoad</key>\n"
            "    <true/>\n"
            "    <key>KeepAlive</key>\n"
            "    <dict>\n"
            "        <key>SuccessfulExit</key>\n"
            "        <false/>\n"
            "    </dict>\n"
            "    <key>ProcessType</key>\n"
            "    <string>Interactive</string>\n"
            "</dict>\n"
            "</plist>\n"
        ) > 0;
    }

    if (ok && (fflush(f) != 0 || ferror(f))) {
        ok = false;
    }
    if (ok && fchmod(fileno(f), 0644) != 0) {
        ok = false;
    }
    if (ok && fsync(fileno(f)) != 0) {
        ok = false;
    }

    int saved_err = errno;
    if (fclose(f) != 0 && ok) {
        ok = false;
        saved_err = errno;
    }

    if (!ok) {
        unlink(tmp_path);
        errno = saved_err;
        perror("write plist");
        return false;
    }

    if (rename(tmp_path, plist_path) != 0) {
        saved_err = errno;
        unlink(tmp_path);
        errno = saved_err;
        perror("rename plist");
        return false;
    }

    return true;
}

static int acquire_instance_lock(void) {
    const char *tmpdir = getenv("TMPDIR");
    if (tmpdir == NULL || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }

    char lock_path[PATH_MAX];
    int n = snprintf(
        lock_path,
        sizeof(lock_path),
        "%s/iscroll.%u.lock",
        tmpdir,
        (unsigned)getuid()
    );
    if (n <= 0 || (size_t)n >= sizeof(lock_path)) {
        return -1;
    }

    int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -1;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -2;
    }

    return fd;
}

static int cmd_run(void) {
    /*
     * Check Accessibility trust BEFORE calling CGEventTapCreate.
     * Calling CGEventTapCreate while untrusted triggers a macOS TCC modal
     * dialog and re-adds the binary to System Settings -> Accessibility.
     * Exiting cleanly (0) ensures launchd (KeepAlive.SuccessfulExit=false)
     * will not respawn this process in a loop.
     */
    if (!AXIsProcessTrusted()) {
        char exe_path[PATH_MAX];
        fprintf(stderr, "iscroll: Accessibility permission not granted; exiting.\n");
        if (get_exe_path(exe_path, sizeof(exe_path))) {
            fprintf(
                stderr,
                "Grant Accessibility permission to: %s\n"
                "(System Settings -> Privacy & Security -> Accessibility)\n",
                exe_path
            );
        }
        return 0;
    }

    int lock_fd = acquire_instance_lock();
    if (lock_fd == -2) {
        fprintf(stderr, "iscroll: another instance is already running.\n");
        return 0;
    }

    CGEventMask mask = CGEventMaskBit(kCGEventScrollWheel);
    g_event_tap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionDefault,
        mask,
        scroll_callback,
        NULL
    );

    if (g_event_tap == NULL) {
        fprintf(stderr, "iscroll: failed to create event tap.\n");
        if (lock_fd >= 0) {
            close(lock_fd);
        }
        return 1;
    }

    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, g_event_tap, 0);
    if (source == NULL) {
        fprintf(stderr, "iscroll: failed to create run loop source.\n");
        CFRelease(g_event_tap);
        g_event_tap = NULL;
        if (lock_fd >= 0) {
            close(lock_fd);
        }
        return 1;
    }

    CFRunLoopRef run_loop = CFRunLoopGetCurrent();
    CFRunLoopAddSource(run_loop, source, kCFRunLoopCommonModes);
    CGEventTapEnable(g_event_tap, true);

    /*
     * Rely on default SIGINT/SIGTERM termination rather than calling
     * CFRunLoopStop from a POSIX signal handler (which is not async-signal-safe
     * and can deadlock on CoreFoundation's internal locks). The kernel cleanly
     * closes the Mach port, lock fd, and event tap on exit.
     */
    g_stop_clean = false;
    CFRunLoopRun();

    CGEventTapEnable(g_event_tap, false);
    CFRunLoopRemoveSource(run_loop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    CFRelease(g_event_tap);
    g_event_tap = NULL;
    if (lock_fd >= 0) {
        close(lock_fd);
    }

    /*
     * Return 0 only if we stopped intentionally (e.g. Accessibility revoked).
     * Otherwise return 1 so launchd restarts the daemon (e.g. after a
     * WindowServer restart).
     */
    return g_stop_clean ? 0 : 1;
}

static int cmd_on(void) {
    char exe_path[PATH_MAX];
    char plist_path[PATH_MAX];

    if (!get_exe_path(exe_path, sizeof(exe_path))) {
        fprintf(stderr, "error: could not resolve executable path\n");
        return 1;
    }
    if (!get_plist_path(plist_path, sizeof(plist_path))) {
        fprintf(stderr, "error: could not resolve LaunchAgents path\n");
        return 1;
    }

    if (get_service_state(NULL) != SERVICE_UNLOADED) {
        if (!bootout_and_wait()) {
            fprintf(stderr, "error: failed to unload existing LaunchAgent\n");
            return 1;
        }
    }

    if (!write_plist_atomic(plist_path, exe_path)) {
        return 1;
    }

    char domain[64];
    char target[128];
    int dn = snprintf(domain, sizeof(domain), "gui/%u", (unsigned)getuid());
    int tn = snprintf(target, sizeof(target), "gui/%u/%s", (unsigned)getuid(), SERVICE_LABEL);
    if (dn <= 0 || (size_t)dn >= sizeof(domain) || tn <= 0 || (size_t)tn >= sizeof(target)) {
        fprintf(stderr, "error: failed to format launchd target\n");
        return 1;
    }

    char *const enable_argv[] = {"launchctl", "enable", target, NULL};
    run_launchctl(enable_argv, true, NULL, 0);

    char *const bootstrap_argv[] = {"launchctl", "bootstrap", domain, plist_path, NULL};
    if (run_launchctl(bootstrap_argv, false, NULL, 0) != 0) {
        fprintf(stderr, "error: failed to load LaunchAgent (%s)\n", plist_path);
        return 1;
    }

    /*
     * Verify the daemon actually stays running under launchd.
     * Note: We intentionally verify via launchd rather than calling
     * AXIsProcessTrusted() here, because in a terminal macOS evaluates TCC
     * against the terminal app (responsible process) rather than iscroll.
     */
    sleep_ms(300);

    int pid = -1;
    ServiceState state = get_service_state(&pid);
    if (state != SERVICE_RUNNING) {
        bootout_and_wait();
        fprintf(
            stderr,
            "error: iscroll could not start (Accessibility permission not granted for %s).\n"
            "Add or re-enable it in:\n"
            "  System Settings -> Privacy & Security -> Accessibility\n"
            "(In the file picker, press Cmd+Shift+. or Cmd+Shift+G to open ~/.local/bin)\n"
            "Then re-run: iscroll on\n",
            exe_path
        );
        return 1;
    }

    if (pid > 0) {
        printf("iscroll enabled (pid %d).\n", pid);
    } else {
        printf("iscroll enabled.\n");
    }
    return 0;
}

static int cmd_off(void) {
    if (get_service_state(NULL) == SERVICE_UNLOADED) {
        printf("iscroll is already disabled.\n");
        return 0;
    }

    if (!bootout_and_wait()) {
        fprintf(stderr, "error: failed to unload LaunchAgent\n");
        return 1;
    }

    printf("iscroll disabled.\n");
    return 0;
}

static int cmd_status(void) {
    int pid = -1;
    ServiceState state = get_service_state(&pid);

    char plist_path[PATH_MAX];
    bool plist_exists = get_plist_path(plist_path, sizeof(plist_path)) &&
                        access(plist_path, F_OK) == 0;

    if (state == SERVICE_RUNNING) {
        if (pid > 0) {
            printf("status:       running (pid %d)\n", pid);
        } else {
            printf("status:       running\n");
        }
    } else if (state == SERVICE_LOADED_STOPPED) {
        printf("status:       loaded, not running (check Accessibility permission)\n");
    } else {
        printf("status:       disabled\n");
    }
    printf("launch agent: %s\n", plist_exists ? plist_path : "not installed");

    return state == SERVICE_RUNNING ? 0 : 1;
}

static int cmd_uninstall(void) {
    if (get_service_state(NULL) != SERVICE_UNLOADED) {
        if (!bootout_and_wait()) {
            fprintf(stderr, "error: failed to unload LaunchAgent; aborting uninstall\n");
            return 1;
        }
    }

    char plist_path[PATH_MAX];
    if (get_plist_path(plist_path, sizeof(plist_path)) && access(plist_path, F_OK) == 0) {
        if (unlink(plist_path) != 0) {
            perror("unlink");
            return 1;
        }
    }

    printf("iscroll uninstalled (LaunchAgent removed).\n");
    return 0;
}

static void print_usage(FILE *out) {
    fprintf(
        out,
        "iscroll - invert mouse wheel scrolling on macOS while keeping trackpad natural scroll\n\n"
        "Usage:\n"
        "  iscroll on          Enable background daemon (starts at login)\n"
        "  iscroll off         Disable background daemon\n"
        "  iscroll status      Show daemon status\n"
        "  iscroll run         Run event tap in the foreground\n"
        "  iscroll uninstall   Disable and remove the LaunchAgent plist\n"
        "  iscroll help        Show this help message\n"
    );
}

int main(int argc, char **argv) {
    if (argc != 2) {
        print_usage(stderr);
        return 2;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "on") == 0) {
        return cmd_on();
    }
    if (strcmp(cmd, "off") == 0) {
        return cmd_off();
    }
    if (strcmp(cmd, "status") == 0) {
        return cmd_status();
    }
    if (strcmp(cmd, "run") == 0) {
        return cmd_run();
    }
    if (strcmp(cmd, "uninstall") == 0) {
        return cmd_uninstall();
    }
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        print_usage(stdout);
        return 0;
    }

    fprintf(stderr, "unknown command: %s\n\n", cmd);
    print_usage(stderr);
    return 2;
}
