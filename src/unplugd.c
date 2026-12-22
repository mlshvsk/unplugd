// SPDX-License-Identifier: Apache-2.0
// unplugd: switch the power of the built-in USB-C ports on an Apple silicon Mac.
//
// Sends the port controller's documented DISC command ("simulate port
// disconnect", TI SLVUBH2B section 4.5.1). DISC always carries a non-zero timer,
// so the port turns itself back on even if this program crashes.
// See docs/research.md for sources. Never writes firmware or configuration.

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { CUT_SECONDS = 255 /* longest DISC timer */, MAX_OFF_SECONDS = 86400, MAX_PORTS = 9 };
enum { REG_MODE = 0x03, REG_CMD1 = 0x08, REG_DATA1 = 0x09, REG_STATUS = 0x1a, REG_POWER = 0x3f };

#define VERSION "0.1.0" // also in CHANGELOG.md
#define SOCKET_REAL "/var/run/unplugd.sock"

// ---- Apple's AppleHPMLib plug-in (layout checked against its exported symbols)
// Based on AppleHPMLib.h, Copyright 2019 osy86, Apache-2.0, as used by macvdmtool. See NOTICE.

typedef struct {
    IUNKNOWN_C_GUTS;
    uint16_t version, revision;
    IOReturn (*Read)(void *, uint64_t chip, uint8_t reg, void *buf, uint64_t max, uint32_t flags,
                     uint64_t *got);
    IOReturn (*Write)(void *, uint64_t chip, uint8_t reg, const void *buf, uint64_t len,
                      uint32_t flags);
    IOReturn (*Command)(void *, uint64_t chip, uint32_t fourcc, uint32_t flags);
} HPMInterface;

static CFUUIDRef uuid(const char *text)
{
    CFStringRef s = CFStringCreateWithCString(NULL, text, kCFStringEncodingASCII);
    CFUUIDRef u = CFUUIDCreateFromString(NULL, s);
    CFRelease(s);
    return u;
}

// ---- State

static bool fake;
static const char *fakeSocket; // each simulated test uses its own

typedef struct {
    int number;                 // 0 until first used
    io_service_t controller;    // AppleHPM service that owns the port
    io_registry_entry_t entry;  // Port-USB-C@N
    HPMInterface **hpm;
    bool wantOff;
    double offUntil;            // 0 = until told otherwise
    double cutEnds;             // when the running cut should expire
    bool leftover;              // cut from before this service started, end unknown
    bool sawPower;              // power seen since the last cut ended
    double retryAt, retryDelay; // after a failed command, wait longer each time
    char problem[200];          // why the wanted state could not be reached
    double fakeEnd;             // simulated chip
    bool fakeBroken;
    size_t fakeCuts;            // commands received
} Port;

static Port *p; // the port being worked on

// ---- Registry lookups (no admin rights needed)

static bool stringProp(io_registry_entry_t e, CFStringRef key, char *out, size_t size)
{
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, key, NULL, 0);
    bool ok = v && CFGetTypeID(v) == CFStringGetTypeID() &&
              CFStringGetCString(v, out, size, kCFStringEncodingUTF8);
    if (v) CFRelease(v);
    return ok;
}

static io_registry_entry_t findPortBelow(io_registry_entry_t e, const char *name, int depth)
{
    io_iterator_t it;
    if (IORegistryEntryGetChildIterator(e, kIOServicePlane, &it)) return 0;
    io_registry_entry_t c, found = 0;
    while (!found && (c = IOIteratorNext(it))) {
        char d[128];
        if (stringProp(c, CFSTR("PortDescription"), d, sizeof d) && !strcmp(d, name)) {
            found = c;
            break;
        }
        if (depth) found = findPortBelow(c, name, depth - 1);
        IOObjectRelease(c);
    }
    IOObjectRelease(it);
    return found;
}

static bool findPort(int number)
{
    char name[32];
    snprintf(name, sizeof name, "Port-USB-C@%d", number);
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("AppleHPM"), &it))
        return false;
    io_service_t s;
    while (!p->entry && (s = IOIteratorNext(it))) {
        if ((p->entry = findPortBelow(s, name, 3))) p->controller = s;
        else IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return p->entry != 0;
}

// Why this port must not be switched, or NULL if it is fine.
static const char *refusal(void)
{
    static char why[160];
    if (fake) return p->number == 2 ? "the Mac is charging from this port" : NULL;
    char type[64] = "";
    stringProp(p->entry, CFSTR("PortTypeDescription"), type, sizeof type);
    if (strcmp(type, "USB-C")) return "not a USB-C port";

    CFTypeRef src = IORegistryEntrySearchCFProperty(p->entry, kIOServicePlane,
                                                    CFSTR("WinningPowerSourceOption"), NULL,
                                                    kIORegistryIterateRecursively);
    if (src) {
        CFRelease(src);
        return "the Mac is charging from this port";
    }
    CFTypeRef t = IORegistryEntryCreateCFProperty(p->entry, CFSTR("TransportsActive"), NULL, 0);
    if (!t || CFGetTypeID(t) != CFArrayGetTypeID()) {
        if (t) CFRelease(t);
        return "cannot tell what is using this port";
    }
    const char *result = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(t); i++) {
        CFTypeRef v = CFArrayGetValueAtIndex(t, i);
        char name[64] = "?";
        if (CFGetTypeID(v) == CFStringGetTypeID())
            CFStringGetCString(v, name, sizeof name, kCFStringEncodingUTF8);
        if (strcmp(name, "CC")) {
            snprintf(why, sizeof why, "port is in use for %s", name);
            result = why;
        }
    }
    CFRelease(t);
    return result;
}

// ---- Controller access (admin rights needed)

static bool openController(void)
{
    IOCFPlugInInterface **plugin = NULL;
    SInt32 score;
    CFUUIDRef type = uuid("12A1DCCF-CF7A-4775-BEE5-9C4319F4CD2B");
    IOReturn r = IOCreatePlugInInterfaceForService(p->controller, type, kIOCFPlugInInterfaceID,
                                                   &plugin, &score);
    CFRelease(type);
    if (r || !plugin) {
        fprintf(stderr, "cannot open the port controller: 0x%x\n", r);
        return false;
    }
    CFUUIDRef iface = uuid("C13ACDD9-209E-4B01-B7BE-E05CD883C7B1");
    HRESULT h = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(iface), (LPVOID *)&p->hpm);
    CFRelease(iface);
    if (h == S_OK && p->hpm) return true;
    fprintf(stderr, "the port controller's interface is not the expected one: 0x%x\n", (unsigned)h);
    IODestroyPlugInInterface(plugin);
    return false;
}

static bool readReg(uint8_t reg, uint8_t out[64])
{
    uint64_t got = 0;
    memset(out, 0, 64);
    return (*p->hpm)->Read(p->hpm, 0, reg, out, 64, 0, &got) == 0;
}

static uint32_t le32(const uint8_t *b)
{
    return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

// Sends one command. On failure fills err.
static bool command(uint32_t fourcc, const void *data, size_t len, char *err, size_t size)
{
    uint8_t b[64];
    IOReturn r = (*p->hpm)->Write(p->hpm, 0, REG_DATA1, data, len, 0);
    if (!r) r = (*p->hpm)->Command(p->hpm, 0, fourcc, 0);
    if (r) {
        snprintf(err, size, "IOReturn 0x%x", r);
        return false;
    }
    if (!readReg(REG_CMD1, b) || le32(b) != 0) {
        snprintf(err, size, "controller rejected it (CMD1 0x%08x)", le32(b));
        return false;
    }
    if (!readReg(REG_DATA1, b) || (b[0] & 0xf)) {
        snprintf(err, size, "task result %u", b[0] & 0xf);
        return false;
    }
    return true;
}

// ---- Chip state and the one command we send

typedef struct {
    bool cutting;  // a DISC timer is running (mode "DISC")
    bool plugged;  // something is attached
    bool powered;  // the port's 5 V output switch is on
} Chip;

static double now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e9; }

// The simulated chip acts like the real one: a cut sent during a cut turns the port on.
static bool readChip(Chip *c)
{
    if (fake) {
        c->cutting = now() < p->fakeEnd;
        if (!c->cutting) p->fakeBroken = false;
        // After a cut the port shows nothing attached for about half a second.
        bool gap = !c->cutting && now() < p->fakeEnd + 0.5;
        c->powered = c->plugged = (!c->cutting && !gap) || p->fakeBroken;
        return true;
    }
    uint8_t mode[64], st[64];
    if (!readReg(REG_MODE, mode) || !readReg(REG_STATUS, st)) return false;
    c->cutting = !memcmp(mode, "DIS", 3);
    c->plugged = st[0] & 1;
    c->powered = (st[1] & 3) == 2; // STATUS bits 9:8, 5 V switch enabled as output
    return true;
}

static bool cut(int seconds, char *err, size_t size)
{
    const char *why = refusal();
    if (why) {
        snprintf(err, size, "refused: %s", why);
        return false;
    }
    if (fake) {
        const char *plan = getenv("UNPLUGD_FAKE_FAIL"); // one letter per command, x = fails
        size_t i = p->fakeCuts++;
        if (plan && i < strlen(plan) && plan[i] == 'x') {
            snprintf(err, size, "simulated failure");
            return false;
        }
        p->fakeBroken = now() < p->fakeEnd;
        p->fakeEnd = now() + seconds;
        return true;
    }
    uint8_t pw[64];
    if (!readReg(REG_POWER, pw) || (pw[0] & 3) == 3) {
        snprintf(err, size, "refused: port is receiving power, or its state is unreadable");
        return false;
    }
    uint8_t delay = (uint8_t)seconds; // never 0: TI defines 0 as "no automatic reconnect"
    if (command('DISC', &delay, 1, err, size)) return true;

    // DISC is lockable. The key is the first four letters of the board name.
    io_name_t board = "";
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault,
                                                 IOServiceMatching("IOPlatformExpertDevice"));
    if (s) {
        IORegistryEntryGetName(s, board);
        IOObjectRelease(s);
    }
    uint8_t key[4] = {board[3], board[2], board[1], board[0]};
    char lockErr[100];
    if (!command('LOCK', key, 4, lockErr, sizeof lockErr)) {
        snprintf(err, size, "unlock failed: %s", lockErr);
        return false;
    }
    return command('DISC', &delay, 1, err, size);
}

static void logLine(const char *fmt, ...)
{
    char t[32];
    time_t clock = time(NULL);
    strftime(t, sizeof t, "%F %T", localtime(&clock));
    printf("%s ", t);
    if (p) printf("port %d: ", p->number);
    va_list a;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
    printf("\n");
    fflush(stdout);
}

// ---- Keeping each port in its wanted state

static Port ports[MAX_PORTS + 1]; // by port number; 0 unused
static int defaultPort = 3;

static volatile sig_atomic_t stop;
static void onSignal(int s) { (void)s; stop = 1; }

static int cutLength(void) { return fake ? 2 : CUT_SECONDS; }

#define NO_PORT "no USB-C port"

// Makes port N (1 to MAX_PORTS) the current one, opening it on first use.
// Returns NULL, or what went wrong.
static const char *selectPort(int n)
{
    p = &ports[n];
    if (p->number) return NULL;
    if (fake ? n > 3 : !findPort(n)) return NO_PORT;
    if (fake ? getenv("UNPLUGD_FAKE_NO_OPEN") != NULL : !openController()) {
        if (p->entry) IOObjectRelease(p->entry);
        if (p->controller) IOObjectRelease(p->controller);
        memset(p, 0, sizeof *p);
        return "cannot open";
    }
    p->number = n;
    const char *crash = fake ? getenv("UNPLUGD_FAKE_CUT") : NULL; // simulates a crash
    if (crash) p->fakeEnd = now() + atoi(crash);
    Chip c;
    p->leftover = readChip(&c) && c.cutting;
    return NULL;
}

static void setOn(void)
{
    p->wantOff = false;
    p->offUntil = 0;
    p->retryAt = p->retryDelay = 0;
}

static void commandWorked(void)
{
    p->retryAt = p->retryDelay = 0;
    p->problem[0] = 0;
}

// Keeps the reason and says when to try again: after 20 ms, then up to 1 s.
static void commandFailed(const char *err)
{
    if (strcmp(p->problem, err)) logLine("command failed: %s", err);
    strlcpy(p->problem, err, sizeof p->problem);
    p->retryDelay = !p->retryDelay ? 0.02 : p->retryDelay < 0.5 ? p->retryDelay * 2 : 1;
    p->retryAt = now() + p->retryDelay;
}

// One step towards the wanted state. A new cut is only sent when no cut is
// running: sending one during a cut turns the port on (seen on MacBookPro18,3).
static void step(void)
{
    Chip c;
    char err[200];
    if (p->wantOff && p->offUntil && now() >= p->offUntil) {
        logLine("time is up, turning on");
        setOn();
    }
    if (!readChip(&c)) {
        strlcpy(p->problem, "cannot read the port controller", sizeof p->problem);
        return;
    }
    if (c.powered) p->sawPower = true;
    if (!c.cutting) p->leftover = false;
    if (p->wantOff && !c.cutting && now() >= p->retryAt) {
        bool renewing = p->cutEnds > 0;
        double late = now() - p->cutEnds;
        if (cut(cutLength(), err, sizeof err)) {
            if (renewing) logLine("cut renewed %.2fs after the last one, power seen: %s", late,
                                  p->sawPower ? "yes" : "no");
            p->cutEnds = now() + cutLength();
            p->sawPower = false;
            commandWorked();
        } else if (!strncmp(err, "refused", 7)) {
            strlcpy(p->problem, err, sizeof p->problem);
            logLine("%s, leaving it on", err);
            setOn(); // do not surprise the owner by cutting it later
        } else {
            commandFailed(err);
        }
    } else if (!p->wantOff) {
        // Replacing a running cut with a 1 s one brings the port back early.
        if (c.cutting && !c.plugged && p->cutEnds - now() > 1) {
            if (now() < p->retryAt) return;
            if (!cut(1, err, sizeof err)) {
                commandFailed(err);
                return;
            }
            commandWorked();
        }
        p->cutEnds = 0;
    }
}

static void stepAll(void)
{
    Port *current = p;
    for (int n = 1; n <= MAX_PORTS; n++)
        if (ports[n].number) {
            p = &ports[n];
            step();
        }
    p = current;
}

// True once the wanted state has lasted. Coming back on, the port first reads as
// empty for about half a second, so "nothing attached" needs longer to count.
static bool settled(double *since)
{
    Chip c;
    double need = 0;
    bool good = false;
    if (readChip(&c)) {
        if (p->wantOff) good = c.cutting && !c.powered;
        else {
            good = !c.cutting && (c.powered || !c.plugged);
            need = c.powered ? 0.3 : 2;
        }
    }
    if (!good) *since = 0;
    else if (!*since) *since = now();
    return good && now() - *since >= need;
}

// ---- Requests, one line each: status | on | off [SECONDS] | toggle, plus --port N
// Replies are one line of JSON.

static void reply(int fd, bool ok, const char *error)
{
    Chip c = {0};
    bool readable = readChip(&c);
    const char *blocked = refusal();
    char left[24] = "null";
    if (p->wantOff && p->offUntil) { // rounded up
        double s = p->offUntil - now();
        snprintf(left, sizeof left, "%ld", s > 0 ? (long)(s + 0.999) : 0);
    }
    dprintf(fd, "{\"ok\":%s,\"port\":%d,\"state\":\"%s\",\"wanted\":\"%s\",\"plugged\":%s,"
                "\"seconds_left\":%s,\"blocked\":%s%s%s,\"error\":%s%s%s}\n",
            ok ? "true" : "false", p->number,
            !readable ? "unknown" : c.cutting && !c.powered ? "off" : "on",
            p->wantOff ? "off" : "on",
            !readable || (c.cutting && !c.plugged) ? "null" : c.plugged ? "true" : "false", left,
            blocked ? "\"" : "", blocked ? blocked : "null", blocked ? "\"" : "",
            error ? "\"" : "", error ? error : "null", error ? "\"" : "");
}

static bool number(const char *text, long max, long *out)
{
    char *end;
    if (!text || *text < '0' || *text > '9') return false;
    *out = strtol(text, &end, 10);
    return !*end && *out >= 1 && *out <= max;
}

static void handle(int fd, char *req)
{
    const char *verb = NULL;
    long sec = 0, n = defaultPort;
    bool valid = true;
    for (char *w; (w = strsep(&req, " "));) {
        if (!*w) continue;
        if (!strcmp(w, "--port")) valid &= number(strsep(&req, " "), MAX_PORTS, &n);
        else if (!verb) verb = w;
        else if (!strcmp(verb, "off") && !sec) valid &= number(w, MAX_OFF_SECONDS, &sec);
        else valid = false;
    }
    bool status = verb && !strcmp(verb, "status"), toggle = verb && !strcmp(verb, "toggle");
    bool off = verb && !strcmp(verb, "off");
    if (!valid || !(status || toggle || off || (verb && !strcmp(verb, "on")))) {
        dprintf(fd, "{\"ok\":false,\"error\":\"use: status | on | off [1-%d] | toggle, "
                    "with --port 1-%d\"}\n", MAX_OFF_SECONDS, MAX_PORTS);
        return;
    }
    const char *trouble = selectPort((int)n);
    if (trouble) {
        dprintf(fd, "{\"ok\":false,\"error\":\"%s %ld%s\"}\n",
                strcmp(trouble, NO_PORT) ? "port" : NO_PORT, n,
                strcmp(trouble, NO_PORT) ? ": cannot open the port controller, see "
                                           "/var/log/unplugd.log" : " on this Mac");
        return;
    }
    if (status) {
        reply(fd, true, NULL);
        return;
    }
    if (toggle) off = !p->wantOff && !p->leftover;
    logLine("request: %s%s", toggle ? "toggle to " : "", off ? "off" : "on");
    commandWorked(); // forget earlier trouble
    if (off) {
        p->wantOff = true;
        p->offUntil = sec ? now() + sec : 0;
    } else {
        setOn();
        // Its end is unknown: count it as a full one, so that step() ends it early.
        if (p->leftover) p->cutEnds = now() + cutLength();
        p->leftover = false;
    }

    // Answer once the port has really changed, or after 5 s. Other ports go on.
    double limit = now() + 5, since = 0;
    bool done = false;
    while (!done && !stop && now() < limit) {
        stepAll();
        if (off && !p->wantOff) break; // refused
        done = settled(&since);
        if (!done) usleep(20000);
    }
    bool ok = done && off == p->wantOff;
    if (!ok && off) setOn(); // it was reported as failed, so do not cut it later after all
    reply(fd, ok, ok ? NULL : p->problem[0] ? p->problem : "port did not change within 5 seconds");
}

// ---- Service

static bool renewalNear(void)
{
    for (int n = 1; n <= MAX_PORTS; n++)
        if (ports[n].wantOff && ports[n].cutEnds - now() < 2) return true;
    return false;
}

// Reads one line, which may arrive in pieces. Ports are looked after meanwhile.
// Returns NULL, or what is wrong with it.
static const char *readRequest(int fd, char *req, size_t size)
{
    size_t n = 0;
    double limit = now() + 1;
    while (!stop && now() < limit) {
        struct pollfd pfd = {fd, POLLIN, 0};
        int ready = poll(&pfd, 1, 10);
        stepAll();
        if (ready <= 0) continue;
        ssize_t r = read(fd, req + n, size - n);
        if (r < 0) break;
        char *end = memchr(req + n, '\n', r);
        n += r;
        if (!end && r) {
            if (n == size) return "the request is too long";
            continue;
        }
        if (!end) { // closed for writing: that ends the line too
            if (!n || n == size) break;
            end = req + n;
        }
        if (end > req && end[-1] == '\r') end--;
        *end = 0;
        return strlen(req) == (size_t)(end - req) ? NULL : "the request is not text";
    }
    return "no complete line received within 1 second";
}

static int serve(void)
{
    const char *path = fake ? fakeSocket : SOCKET_REAL;
    const char *ownerText = getenv("UNPLUGD_UID") ? getenv("UNPLUGD_UID") : getenv("SUDO_UID");
    uid_t owner = fake ? getuid() : ownerText ? (uid_t)atoi(ownerText) : 0;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strlcpy(a.sun_path, path, sizeof a.sun_path);

    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe >= 0 && !connect(probe, (void *)&a, sizeof a))
        return fprintf(stderr, "the service is already running\n"), 1;
    close(probe);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(path);
    umask(0177); // only the owner may talk to it
    if (fd < 0 || bind(fd, (void *)&a, sizeof a) || listen(fd, 8) ||
        (!fake && chown(path, owner, (gid_t)-1))) {
        perror(path);
        return 1;
    }
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    signal(SIGPIPE, SIG_IGN);

    p = NULL;
    logLine("ready, default port %d", defaultPort);
    while (!stop) {
        // Look closely when a cut is about to end, so the next one starts at once.
        struct pollfd pfd = {fd, POLLIN, 0};
        int ready = poll(&pfd, 1, renewalNear() ? 10 : 1000);
        stepAll(); // on every pass, so that steady requests cannot hold up a renewal
        if (ready <= 0) continue;
        int c = accept(fd, NULL, NULL);
        if (c < 0) continue;
        uid_t uid;
        gid_t gid;
        char req[64];
        if (!getpeereid(c, &uid, &gid) && (uid == owner || uid == 0)) {
            const char *wrong = readRequest(c, req, sizeof req);
            if (wrong) dprintf(c, "{\"ok\":false,\"error\":\"%s\"}\n", wrong);
            else handle(c, req);
        }
        close(c);
    }
    unlink(path);
    for (int n = 1; n <= MAX_PORTS; n++)
        if (ports[n].wantOff) {
            p = &ports[n];
            setOn();
        }
    stepAll();
    p = NULL;
    logLine("stopped, ports left on");
    return 0;
}

// ---- Command line

static bool json;

// Reports a failure, as JSON on stdout or as text on stderr. Returns the exit code.
static int fail(int code, const char *why)
{
    if (json) printf("{\"ok\":false,\"error\":\"%s\"}\n", why);
    else fprintf(stderr, "unplugd: %s\n", why);
    return code;
}

// Sends one request. Returns 0, or the exit code after reporting the failure.
static int ask(const char *req, char *out, size_t size)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strlcpy(a.sun_path, fake ? fakeSocket : SOCKET_REAL, sizeof a.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return fail(1, strerror(errno));
    if (connect(fd, (void *)&a, sizeof a)) {
        bool denied = errno == EACCES;
        close(fd);
        return denied ? fail(1, "only the user who installed the service may use it")
                      : fail(3, "the service is not running");
    }
    struct timeval tv = {30, 0}; // several slow requests may be waiting before this one
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    dprintf(fd, "%s\n", req);
    size_t n = 0;
    ssize_t r;
    while (n < size - 1 && (r = read(fd, out + n, size - 1 - n)) > 0) n += r;
    out[n] = 0;
    close(fd);
    return n && out[n - 1] == '\n' ? 0 : fail(1, "no answer from the service");
}

// Copies the text value of a key from a reply, or "" if it is not text.
static void field(const char *json, const char *key, char *out, size_t size)
{
    char k[40];
    snprintf(k, sizeof k, "\"%s\":\"", key);
    const char *v = strstr(json, k);
    *out = 0;
    if (v) {
        strlcpy(out, v + strlen(k), size);
        out[strcspn(out, "\"")] = 0;
    }
}

static int listPorts(void)
{
    char req[40], out[700], state[20], text[300];
    int found = 0, failed = 0;
    for (int n = 1; n <= MAX_PORTS; n++) {
        snprintf(req, sizeof req, "status --port %d", n);
        int code = ask(req, out, sizeof out);
        if (code) return code;
        bool ok = strstr(out, "\"ok\":true");
        field(out, ok ? "blocked" : "error", text, sizeof text);
        if (!ok && strstr(text, NO_PORT)) continue;
        found++;
        if (json) fputs(out, stdout);
        else if (!ok) fprintf(stderr, "unplugd: %s\n", text);
        else {
            field(out, "state", state, sizeof state);
            printf("%d  %-4s %s%s%s\n", n, state,
                   strstr(out, "\"plugged\":true") ? "in use"
                   : strstr(out, "\"plugged\":false") ? "empty" : "",
                   *text ? ", cannot be switched: " : "", text);
        }
        if (!ok) failed = 1;
    }
    return found ? failed : fail(1, "no USB-C ports found on this Mac");
}

static const char usage[] =
    "usage: unplugd on                turn the port on\n"
    "       unplugd off [SECONDS]     turn it off, for good or for 1 to 86400 seconds\n"
    "       unplugd toggle            switch to the other state\n"
    "       unplugd status            print on or off\n"
    "       unplugd ports             list the ports\n"
    "options: --port N (1 to 9), --json, --version, --help\n"
    "service: sudo unplugd serve [--port N]     N is the default port\n";

static int misuse(void)
{
    if (json) return fail(2, "wrong usage, see unplugd --help");
    fputs(usage, stderr);
    return 2;
}

int main(int argc, char **argv)
{
    char req[64] = "", out[700], text[300];
    const char *verb = NULL;
    bool valid = true;
    signal(SIGPIPE, SIG_IGN);
    for (int i = 1; i < argc; i++) {
        const char *w = argv[i];
        if (!strcmp(w, "--help") || !strcmp(w, "-h") || !strcmp(w, "help"))
            return fputs(usage, stdout), 0;
        if (!strcmp(w, "--version")) return puts("unplugd " VERSION), 0;
        if (!strcmp(w, "--fake")) {
            fake = true;
            fakeSocket = getenv("UNPLUGD_FAKE_SOCKET");
            if (!fakeSocket) fakeSocket = "/tmp/unplugd-fake.sock";
        } else if (!strcmp(w, "--json")) json = true;
        else {
            // An empty word is most likely an unset variable in a script. Dropping it
            // would turn "off for N seconds" into "off for good".
            if (!*w || w[strcspn(w, " \t\r\n")]) valid = false;
            if (*req) strlcat(req, " ", sizeof req);
            if (!strncmp(w, "--port=", 7)) {
                strlcat(req, "--port ", sizeof req);
                if (!w[7]) valid = false;
                w += 7;
                if (!verb) verb = "--port";
            } else if (!verb) verb = w;
            if (strlcat(req, w, sizeof req) >= sizeof req - 1) valid = false;
        }
    }
    if (!verb || !valid) return misuse();
    if (!strcmp(req, "ports")) return listPorts();
    if (!strcmp(verb, "serve")) {
        long n = 3;
        char extra;
        if (strcmp(req, "serve") &&
            (sscanf(req, "serve --port %ld%c", &n, &extra) != 1 || n < 1 || n > MAX_PORTS))
            return misuse();
        defaultPort = (int)n;
        if (!fake && geteuid()) return fail(1, "serve needs sudo");
        return serve();
    }
    if (strcmp(verb, "on") && strcmp(verb, "off") && strcmp(verb, "toggle") &&
        strcmp(verb, "status") && strcmp(verb, "--port"))
        return misuse();
    int code = ask(req, out, sizeof out);
    if (code) return code;
    bool ok = strstr(out, "\"ok\":true");
    field(out, ok ? "state" : "error", text, sizeof text);
    if (json) fputs(out, stdout);
    else if (ok) puts(text);
    else fprintf(stderr, "unplugd: %s\n", text);
    return ok ? 0 : !strncmp(text, "use:", 4) ? 2 : 1;
}
