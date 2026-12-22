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
#include <math.h>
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
} Port;

static double now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e9; }

static uint32_t le32(const uint8_t *b)
{
    return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

// ---- Simulated Mac for the tests: ports 1 to 3, port 2 is charging it
// Stands in for Apple's plug-in, so that everything above the registers is the real code.
// The UNPLUGD_FAKE_* variables that change its behavior are described in test/fake.sh.

#define FAKE_BOARD "J314sAP"

typedef struct {
    HPMInterface *functions; // must be first: this is what the plug-in's callers see
    double end;              // when the running cut expires
    double onAt;             // when the port comes on during the cut, if ever
    bool locked;
    size_t commands, powerReads; // so far
    char fate;               // of the last command, see UNPLUGD_FAKE_FAIL
    uint32_t cmd1;
    uint8_t data1[64];
} FakeChip;

// The letter for the i-th event in a plan from the environment.
static char planned(const char *variable, size_t i)
{
    const char *plan = getenv(variable);
    return plan && i < strlen(plan) ? plan[i] : '.';
}

static IOReturn fakeRead(void *self, uint64_t chip, uint8_t reg, void *buf, uint64_t max,
                         uint32_t flags, uint64_t *got)
{
    (void)chip, (void)flags;
    FakeChip *f = self;
    uint8_t r[64] = {0};
    if (reg == REG_CMD1 && (f->fate == 'c' || f->fate == 'l')) return kIOReturnError;
    if (reg == REG_DATA1 && f->fate == 'd') return kIOReturnError;
    if (reg == REG_MODE && getenv("UNPLUGD_FAKE_NO_READ")) return kIOReturnError;
    if (reg == REG_POWER && planned("UNPLUGD_FAKE_POWER_FAIL", f->powerReads++) == 'x')
        return kIOReturnError;
    bool cutting = now() < f->end;
    // After a cut the port shows nothing attached for about half a second.
    bool on = now() >= (cutting ? f->onAt : f->end + 0.5);
    if (reg == REG_MODE) memcpy(r, cutting ? "DISC" : "APP ", 4);
    else if (reg == REG_CMD1) memcpy(r, &f->cmd1, 4);
    else if (reg == REG_DATA1) memcpy(r, f->data1, sizeof r);
    else if (reg == REG_STATUS) r[0] = on ? 1 : 0, r[1] = on ? 2 : 0;
    else if (reg == REG_POWER) r[0] = getenv("UNPLUGD_FAKE_SINK") ? 3 : 0;
    else return kIOReturnBadArgument;
    *got = max < sizeof r ? max : sizeof r;
    memcpy(buf, r, *got);
    return 0;
}

static IOReturn fakeWrite(void *self, uint64_t chip, uint8_t reg, const void *buf, uint64_t len,
                          uint32_t flags)
{
    (void)chip, (void)flags;
    FakeChip *f = self;
    if (reg != REG_DATA1 || len > sizeof f->data1) return kIOReturnBadArgument;
    memcpy(f->data1, buf, len);
    return 0;
}

static IOReturn fakeCommand(void *self, uint64_t chip, uint32_t fourcc, uint32_t flags)
{
    (void)chip, (void)flags;
    FakeChip *f = self;
    printf("chip received %s\n", fourcc == 'DISC' ? "DISC" : fourcc == 'LOCK' ? "LOCK" : "?");
    fflush(stdout);
    f->fate = planned("UNPLUGD_FAKE_FAIL", f->commands++);
    if (f->fate == 'x') return kIOReturnError;
    if (f->fate == 'l') return 0;
    f->cmd1 = 0;
    uint8_t result = 0;
    if (f->fate == '!' || (fourcc != 'DISC' && fourcc != 'LOCK')) {
        f->cmd1 = le32((const uint8_t *)"!CMD");
    } else if (fourcc == 'LOCK') {
        // The key goes in backwards.
        for (int k = 0; k < 4; k++)
            if (f->data1[k] != FAKE_BOARD[3 - k]) result = 3;
        if (!result) f->locked = false;
    } else if (f->locked) {
        result = 3;
    } else {
        // A cut sent during a cut turns the port on, within about 0.6 s.
        f->onAt = now() < f->end ? now() + 0.6 : INFINITY;
        f->end = f->data1[0] ? now() + f->data1[0] : INFINITY; // 0: never reconnects
    }
    f->data1[0] = result;
    return 0;
}

static HPMInterface **openFake(int number)
{
    static HPMInterface functions = {.Read = fakeRead, .Write = fakeWrite, .Command = fakeCommand};
    static FakeChip chips[MAX_PORTS + 1];
    if (getenv("UNPLUGD_FAKE_NO_OPEN")) return NULL;
    FakeChip *f = &chips[number];
    f->functions = &functions;
    f->locked = getenv("UNPLUGD_FAKE_LOCKED");
    const char *crash = getenv("UNPLUGD_FAKE_CUT");
    if (crash) f->end = now() + atoi(crash);
    f->onAt = INFINITY;
    return &f->functions;
}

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

static bool findPort(Port *p, int number)
{
    if (fake) return number <= 3;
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

// What macOS says about the use of a port.
typedef struct {
    char type[64];        // "USB-C"
    bool charging;        // the Mac takes its power from this port
    bool transportsKnown;
    char transport[64];   // in use for this, "" if nothing but power
} PortUse;

static void readUse(Port *p, PortUse *u)
{
    memset(u, 0, sizeof *u);
    if (fake) {
        const char *transport = getenv("UNPLUGD_FAKE_TRANSPORT");
        strlcpy(u->type, "USB-C", sizeof u->type);
        u->charging = p->number == 2;
        u->transportsKnown = true;
        if (transport) strlcpy(u->transport, transport, sizeof u->transport);
        return;
    }
    stringProp(p->entry, CFSTR("PortTypeDescription"), u->type, sizeof u->type);

    CFTypeRef src = IORegistryEntrySearchCFProperty(p->entry, kIOServicePlane,
                                                    CFSTR("WinningPowerSourceOption"), NULL,
                                                    kIORegistryIterateRecursively);
    u->charging = src != NULL;
    if (src) CFRelease(src);

    CFTypeRef t = IORegistryEntryCreateCFProperty(p->entry, CFSTR("TransportsActive"), NULL, 0);
    u->transportsKnown = t && CFGetTypeID(t) == CFArrayGetTypeID();
    for (CFIndex i = 0; u->transportsKnown && i < CFArrayGetCount(t); i++) {
        CFTypeRef v = CFArrayGetValueAtIndex(t, i);
        char name[64] = "?";
        if (CFGetTypeID(v) == CFStringGetTypeID())
            CFStringGetCString(v, name, sizeof name, kCFStringEncodingUTF8);
        // A name that is empty or unreadable still means that the port is in use.
        if (strcmp(name, "CC")) strlcpy(u->transport, *name ? name : "?", sizeof u->transport);
    }
    if (t) CFRelease(t);
}

// Why this port must not be switched, or NULL if it is fine.
static const char *refusal(Port *p)
{
    static char why[160];
    PortUse u;
    readUse(p, &u);
    if (strcmp(u.type, "USB-C")) return "not a USB-C port";
    if (u.charging) return "the Mac is charging from this port";
    if (!u.transportsKnown) return "cannot tell what is using this port";
    if (!*u.transport) return NULL;
    snprintf(why, sizeof why, "port is in use for %s", u.transport);
    return why;
}

// ---- Controller access (admin rights needed)

static bool openController(Port *p, int number)
{
    if (fake) return (p->hpm = openFake(number)) != NULL;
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

static bool readReg(Port *p, uint8_t reg, uint8_t out[64])
{
    uint64_t got = 0;
    memset(out, 0, 64);
    return (*p->hpm)->Read(p->hpm, 0, reg, out, 64, 0, &got) == 0;
}

typedef enum {
    DONE,
    REFUSED,     // the port must not be switched: give up
    NOT_SENT,    // no command was sent: try again
    REJECTED,    // the command was turned down, perhaps because it is locked
    UNCONFIRMED, // sent, but the result cannot be read: it may have worked
} Result;

// Sends one command. Unless DONE, fills err.
static Result command(Port *p, uint32_t fourcc, const void *data, size_t len, char *err,
                      size_t size)
{
    uint8_t cmd[64], result[64];
    IOReturn r = (*p->hpm)->Write(p->hpm, 0, REG_DATA1, data, len, 0);
    if (r) {
        snprintf(err, size, "cannot write its data (IOReturn 0x%x)", r);
        return NOT_SENT;
    }
    r = (*p->hpm)->Command(p->hpm, 0, fourcc, 0);
    if (r) {
        snprintf(err, size, "IOReturn 0x%x", r);
        return REJECTED;
    }
    if (!readReg(p, REG_CMD1, cmd) || (!le32(cmd) && !readReg(p, REG_DATA1, result))) {
        snprintf(err, size, "sent, but cannot read the result");
        return UNCONFIRMED;
    }
    if (le32(cmd)) {
        snprintf(err, size, "controller rejected it (CMD1 0x%08x)", le32(cmd));
        return REJECTED;
    }
    if (result[0] & 0xf) {
        snprintf(err, size, "task result %u", result[0] & 0xf);
        return REJECTED;
    }
    return DONE;
}

// ---- Chip state and the one command we send

typedef struct {
    bool cutting;  // a DISC timer is running (mode "DISC")
    bool plugged;  // something is attached
    bool powered;  // the port's 5 V output switch is on
} Chip;

static bool readChip(Port *p, Chip *c)
{
    uint8_t mode[64], st[64];
    if (!readReg(p, REG_MODE, mode) || !readReg(p, REG_STATUS, st)) return false;
    c->cutting = !memcmp(mode, "DIS", 3);
    c->plugged = st[0] & 1;
    c->powered = (st[1] & 3) == 2; // STATUS bits 9:8, 5 V switch enabled as output
    return true;
}

static void boardName(io_name_t board)
{
    if (fake) {
        strlcpy(board, FAKE_BOARD, sizeof(io_name_t));
        return;
    }
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault,
                                                 IOServiceMatching("IOPlatformExpertDevice"));
    if (s) {
        IORegistryEntryGetName(s, board);
        IOObjectRelease(s);
    }
}

// Cuts the power for some seconds. Unless DONE, fills err.
static Result cut(Port *p, int seconds, char *err, size_t size)
{
    const char *why = refusal(p);
    if (why) {
        snprintf(err, size, "refused: %s", why);
        return REFUSED;
    }
    uint8_t pw[64];
    if (!readReg(p, REG_POWER, pw)) {
        snprintf(err, size, "cannot read whether the port is receiving power");
        return NOT_SENT;
    }
    if ((pw[0] & 3) == 3) {
        snprintf(err, size, "refused: port is receiving power");
        return REFUSED;
    }
    uint8_t delay = (uint8_t)seconds; // never 0: TI defines 0 as "no automatic reconnect"
    char discErr[90], lockErr[90];
    Result r = command(p, 'DISC', &delay, 1, discErr, sizeof discErr);
    if (r == DONE) return DONE;
    if (r != REJECTED) { // do not send it twice: that would turn the port on
        snprintf(err, size, "DISC: %s", discErr);
        return r;
    }

    // DISC is lockable. The key is the first four letters of the board name.
    io_name_t board = "";
    boardName(board);
    uint8_t key[4] = {board[3], board[2], board[1], board[0]};
    if (command(p, 'LOCK', key, 4, lockErr, sizeof lockErr) != DONE) {
        snprintf(err, size, "DISC: %s; LOCK: %s", discErr, lockErr);
        return REJECTED;
    }
    r = command(p, 'DISC', &delay, 1, discErr, sizeof discErr);
    if (r != DONE) snprintf(err, size, "DISC after LOCK: %s", discErr);
    return r;
}

// The port may be NULL.
static void logLine(const Port *p, const char *fmt, ...)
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
static int wakeUp[2]; // a pipe, so that a signal also ends a poll() that is about to start
static void onSignal(int s)
{
    (void)s;
    stop = 1;
    (void)!write(wakeUp[1], "", 1);
}

static int cutLength(void)
{
    const char *length = getenv("UNPLUGD_FAKE_LENGTH");
    return !fake ? CUT_SECONDS : length ? atoi(length) : 2;
}

#define NO_PORT "no USB-C port" // also how the client recognizes it

typedef enum { SELECTED, MISSING, UNOPENED } Selection;

// Opens port N on first use.
static Selection selectPort(Port *p, int n)
{
    if (p->number) return SELECTED;
    if (!findPort(p, n)) return MISSING;
    if (!openController(p, n)) {
        if (p->entry) IOObjectRelease(p->entry);
        if (p->controller) IOObjectRelease(p->controller);
        memset(p, 0, sizeof *p);
        return UNOPENED;
    }
    p->number = n;
    Chip c;
    p->leftover = readChip(p, &c) && c.cutting;
    return SELECTED;
}

static void setOn(Port *p)
{
    p->wantOff = false;
    p->offUntil = 0;
    p->retryAt = p->retryDelay = 0;
}

static void clearTrouble(Port *p)
{
    p->retryAt = p->retryDelay = 0;
    p->problem[0] = 0;
}

// Keeps the reason, and logs it unless it is still the same.
static void trouble(Port *p, const char *what, const char *why)
{
    if (strcmp(p->problem, why)) logLine(p, "%s%s", what, why);
    strlcpy(p->problem, why, sizeof p->problem);
}

// Also says when to try again: after 20 ms, then up to 1 s.
static void commandFailed(Port *p, const char *err)
{
    trouble(p, "command failed: ", err);
    p->retryDelay = !p->retryDelay ? 0.02 : p->retryDelay < 0.5 ? p->retryDelay * 2 : 1;
    p->retryAt = now() + p->retryDelay;
}

// One step towards the wanted state. A new cut is only sent when no cut is
// running: sending one during a cut turns the port on (seen on MacBookPro18,3).
static void step(Port *p)
{
    Chip c;
    char err[200];
    if (p->wantOff && p->offUntil && now() >= p->offUntil) {
        logLine(p, "time is up, turning on");
        setOn(p);
    }
    if (!readChip(p, &c)) {
        trouble(p, "", "cannot read the port controller");
        return;
    }
    if (c.powered) p->sawPower = true;
    if (!c.cutting) p->leftover = false;
    if (p->wantOff && !c.cutting && now() >= p->retryAt) {
        bool renewing = p->cutEnds > 0;
        double late = now() - p->cutEnds;
        Result r = cut(p, cutLength(), err, sizeof err);
        if (r == REFUSED) {
            strlcpy(p->problem, err, sizeof p->problem);
            logLine(p, "%s, leaving it on", err);
            setOn(p); // do not surprise the owner by cutting it later
            return;
        }
        if (r == DONE) {
            if (renewing) logLine(p, "cut renewed %.2fs after the last one, power seen: %s", late,
                                  p->sawPower ? "yes" : "no");
            clearTrouble(p);
        } else {
            commandFailed(p, err);
        }
        if (r == DONE || r == UNCONFIRMED) { // if it did not work, the next step sees that
            p->cutEnds = now() + cutLength();
            p->sawPower = false;
        }
    } else if (!p->wantOff) {
        // Replacing a running cut with a 1 s one brings the port back early.
        if (c.cutting && !c.plugged && p->cutEnds - now() > 1) {
            if (now() < p->retryAt) return;
            Result r = cut(p, 1, err, sizeof err);
            if (r != DONE) {
                commandFailed(p, err);
                // If it did work, the cut is over by then. If not, it is sent again.
                if (r == UNCONFIRMED) p->retryAt = now() + 1.5;
                return;
            }
            clearTrouble(p);
        }
        p->cutEnds = 0;
    }
}

static void stepAll(void)
{
    for (int n = 1; n <= MAX_PORTS; n++)
        if (ports[n].number) step(&ports[n]);
}

// True once the wanted state has lasted. Coming back on, the port first reads as
// empty for about half a second, so "nothing attached" needs longer to count.
static bool settled(Port *p, double *since)
{
    Chip c;
    double need = 0;
    bool good = false;
    if (readChip(p, &c)) {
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

// ---- Requests, the same on the command line and on the socket

typedef enum { STATUS, ON, OFF, TOGGLE, PORTS, SERVE, NO_VERB } Verb; // the last is not one
static const char *const verbs[] = {"status", "on", "off", "toggle", "ports", "serve"};

typedef struct {
    Verb verb;
    long seconds; // for OFF, 0 = until told otherwise
    long port;    // 0 = the default
} Request;

static bool number(const char *text, long max, long *out)
{
    char *end;
    if (*text < '0' || *text > '9') return false;
    *out = strtol(text, &end, 10);
    return !*end && *out >= 1 && *out <= max;
}

// An empty word is never skipped: it is most likely an unset variable in a script, and
// dropping it would turn "off for N seconds" into "off for good".
static bool parse(char *const *words, int count, Request *r)
{
    *r = (Request){.verb = NO_VERB};
    for (int i = 0; i < count; i++) {
        const char *w = words[i];
        if (!strcmp(w, "--port")) {
            if (++i == count || !number(words[i], MAX_PORTS, &r->port)) return false;
        } else if (!strncmp(w, "--port=", 7)) {
            if (!number(w + 7, MAX_PORTS, &r->port)) return false;
        } else if (r->verb == NO_VERB) {
            for (r->verb = 0; r->verb < NO_VERB && strcmp(w, verbs[r->verb]);) r->verb++;
            if (r->verb == NO_VERB) return false;
        } else if (r->verb != OFF || r->seconds || !number(w, MAX_OFF_SECONDS, &r->seconds)) {
            return false;
        }
    }
    return r->verb != NO_VERB && !(r->verb == PORTS && r->port);
}

// ---- Answering requests, with one line of JSON each

// Fills out with the text as a JSON string, or with null.
static const char *quote(const char *text, char *out, size_t size)
{
    if (!text) return "null";
    size_t n = 0;
    out[n++] = '"';
    for (; *text && n + 4 <= size; text++) {
        if (*text == '"' || *text == '\\') out[n++] = '\\';
        out[n++] = (unsigned char)*text < ' ' ? '?' : *text;
    }
    out[n++] = '"';
    out[n] = 0;
    return out;
}

// For a request that did not reach a port.
static void replyError(int fd, const char *fmt, ...)
{
    char text[200], q[404];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    dprintf(fd, "{\"ok\":false,\"error\":%s}\n", quote(text, q, sizeof q));
}

static void reply(int fd, Port *p, bool ok, const char *error)
{
    Chip c = {0};
    bool readable = readChip(p, &c);
    char left[24] = "null", blocked[404], problem[404];
    if (p->wantOff && p->offUntil) { // rounded up
        double s = p->offUntil - now();
        snprintf(left, sizeof left, "%ld", s > 0 ? (long)(s + 0.999) : 0);
    }
    dprintf(fd, "{\"ok\":%s,\"port\":%d,\"state\":\"%s\",\"wanted\":\"%s\",\"plugged\":%s,"
                "\"seconds_left\":%s,\"blocked\":%s,\"error\":%s}\n",
            ok ? "true" : "false", p->number,
            !readable ? "unknown" : c.cutting && !c.powered ? "off" : "on",
            p->wantOff ? "off" : "on",
            !readable || (c.cutting && !c.plugged) ? "null" : c.plugged ? "true" : "false", left,
            quote(refusal(p), blocked, sizeof blocked), quote(error, problem, sizeof problem));
}

static void apply(Port *p, const Request *r)
{
    bool off = r->verb == TOGGLE ? !p->wantOff && !p->leftover : r->verb == OFF;
    logLine(p, "request: %s%s", r->verb == TOGGLE ? "toggle to " : "", off ? "off" : "on");
    clearTrouble(p);
    if (off) {
        p->wantOff = true;
        p->offUntil = r->seconds ? now() + r->seconds : 0;
    } else {
        setOn(p);
        // Its end is unknown: count it as a full one, so that step() ends it early.
        if (p->leftover) p->cutEnds = now() + cutLength();
        p->leftover = false;
    }
}

// Returns true once the port has really changed, or false after 5 s. Other ports go on.
static bool waitForChange(Port *p)
{
    bool off = p->wantOff;
    double limit = now() + 5, since = 0;
    while (!stop && now() < limit) {
        stepAll();
        if (off && !p->wantOff) return false; // refused
        if (settled(p, &since)) return true;
        usleep(20000);
    }
    return false;
}

static void handle(int fd, char *line)
{
    char *words[32]; // enough for any line that readRequest() lets through
    int count = 0;
    for (char *w; count < 32 && (w = strsep(&line, " "));)
        if (*w) words[count++] = w;
    Request r;
    if (line || !parse(words, count, &r) || r.verb == PORTS || r.verb == SERVE) {
        replyError(fd, "use: status | on | off [1-%d] | toggle, with --port 1-%d",
                   MAX_OFF_SECONDS, MAX_PORTS);
        return;
    }
    int n = r.port ? (int)r.port : defaultPort;
    Port *p = &ports[n];
    switch (selectPort(p, n)) {
    case MISSING:
        replyError(fd, NO_PORT " %d on this Mac", n);
        return;
    case UNOPENED:
        replyError(fd, "port %d: cannot open the port controller, see /var/log/unplugd.log", n);
        return;
    case SELECTED:
        break;
    }
    if (r.verb == STATUS) {
        reply(fd, p, true, NULL);
        return;
    }
    apply(p, &r);
    bool ok = waitForChange(p);
    if (!ok && p->wantOff) setOn(p); // it was reported as failed, so do not cut it later after all
    reply(fd, p, ok, ok ? NULL : p->problem[0] ? p->problem
                                               : "port did not change within 5 seconds");
}

// ---- Service

// How long the service may sleep, in ms, or -1 if there is nothing to do before a request.
static int idleTime(void)
{
    double wait = INFINITY;
    for (int n = 1; n <= MAX_PORTS; n++) {
        const Port *p = &ports[n];
        if (p->wantOff) {
            // At least every second: the timeout may stand still while the Mac sleeps.
            wait = fmin(wait, 1);
            if (p->offUntil) wait = fmin(wait, p->offUntil - now());
            // Look closely when a cut is about to end, so the next one starts at once.
            if (p->cutEnds - now() < 2) wait = 0;
        } else if (p->cutEnds > 0) { // not turned back on yet
            wait = fmin(wait, p->retryAt > now() ? p->retryAt - now() : 1);
        }
    }
    return isinf(wait) ? -1 : (int)(fmax(wait, 0.01) * 1000);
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
    if (pipe(wakeUp)) {
        perror("pipe");
        return 1;
    }
    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
    signal(SIGPIPE, SIG_IGN);

    logLine(NULL, "ready, default port %d", defaultPort);
    while (!stop) {
        struct pollfd pfd[2] = {{fd, POLLIN, 0}, {wakeUp[0], POLLIN, 0}};
        int ready = poll(pfd, 2, idleTime());
        stepAll(); // on every pass, so that steady requests cannot hold up a renewal
        if (ready <= 0 || !pfd[0].revents) continue;
        int c = accept(fd, NULL, NULL);
        if (c < 0) continue;
        uid_t uid;
        gid_t gid;
        char req[64];
        if (!getpeereid(c, &uid, &gid) && (uid == owner || uid == 0)) {
            const char *wrong = readRequest(c, req, sizeof req);
            if (wrong) replyError(c, "%s", wrong);
            else handle(c, req);
        }
        close(c);
    }
    unlink(path);
    for (int n = 1; n <= MAX_PORTS; n++)
        if (ports[n].wantOff) setOn(&ports[n]);
    stepAll();
    logLine(NULL, "stopped, ports left on");
    return 0;
}

// ---- Command line

static bool json;

// Reports a failure, as JSON on stdout or as text on stderr. Returns the exit code.
static int fail(int code, const char *why)
{
    char q[404];
    if (json) printf("{\"ok\":false,\"error\":%s}\n", quote(why, q, sizeof q));
    else fprintf(stderr, "unplugd: %s\n", why);
    return code;
}

// Sends one request. Returns 0, or the exit code after reporting the failure.
static int ask(const Request *q, char *out, size_t size)
{
    char seconds[24] = "", port[32] = "";
    if (q->seconds) snprintf(seconds, sizeof seconds, " %ld", q->seconds);
    if (q->port) snprintf(port, sizeof port, " --port %ld", q->port);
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
    dprintf(fd, "%s%s%s\n", verbs[q->verb], seconds, port);
    size_t n = 0;
    ssize_t r;
    while (n < size - 1 && (r = read(fd, out + n, size - 1 - n)) > 0) n += r;
    out[n] = 0;
    close(fd);
    return n && out[n - 1] == '\n' ? 0 : fail(1, "no answer from the service");
}

// Copies the text value of a key from a reply, or "" if it is not text.
static void field(const char *reply, const char *key, char *out, size_t size)
{
    char k[40];
    snprintf(k, sizeof k, "\"%s\":\"", key);
    const char *v = strstr(reply, k);
    size_t n = 0;
    for (v = v ? v + strlen(k) : ""; *v && *v != '"' && n < size - 1; v++) {
        if (*v == '\\' && v[1]) v++;
        out[n++] = *v;
    }
    out[n] = 0;
}

static int listPorts(void)
{
    char out[1200], state[20], text[300];
    int found = 0, failed = 0;
    for (int n = 1; n <= MAX_PORTS; n++) {
        int code = ask(&(Request){.verb = STATUS, .port = n}, out, sizeof out);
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
    char out[1200], text[300];
    int count = 0; // words of the request, moved to the front of argv
    signal(SIGPIPE, SIG_IGN);
    for (int i = 1; i < argc; i++) {
        char *w = argv[i];
        if (!strcmp(w, "--help") || !strcmp(w, "-h") || !strcmp(w, "help"))
            return fputs(usage, stdout), 0;
        if (!strcmp(w, "--version")) return puts("unplugd " VERSION), 0;
        if (!strcmp(w, "--fake")) {
            fake = true;
            fakeSocket = getenv("UNPLUGD_FAKE_SOCKET");
            if (!fakeSocket) fakeSocket = "/tmp/unplugd-fake.sock";
        } else if (!strcmp(w, "--json")) json = true;
        else argv[count++] = w;
    }
    Request r;
    if (!parse(argv, count, &r)) return misuse();
    if (r.verb == PORTS) return listPorts();
    if (r.verb == SERVE) {
        if (r.port) defaultPort = (int)r.port;
        if (!fake && geteuid()) return fail(1, "serve needs sudo");
        return serve();
    }
    int code = ask(&r, out, sizeof out);
    if (code) return code;
    bool ok = strstr(out, "\"ok\":true");
    field(out, ok ? "state" : "error", text, sizeof text);
    if (json) fputs(out, stdout);
    else if (ok) puts(text);
    else fprintf(stderr, "unplugd: %s\n", text);
    return ok ? 0 : 1;
}
