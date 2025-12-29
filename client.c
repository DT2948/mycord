#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>

static volatile sig_atomic_t g_exit_requested = 0;

static void handle_sigint(int sig) {
    (void)sig;
    g_exit_requested = 1;
}


#define USERNAME_LEN        32
#define MESSAGE_LEN         1024
#define DEFAULT_PORT        8080
#define DEFAULT_IP          "127.0.0.1"

enum {
    MSG_LOGIN        = 0,
    MSG_LOGOUT       = 1,
    MSG_MESSAGE_SEND = 2,
    MSG_MESSAGE_RECV = 10,
    MSG_DISCONNECT   = 12,
    MSG_SYSTEM       = 13
};

typedef struct __attribute__((packed)) Message {
    uint32_t type;
    uint32_t timestamp;
    char     username[USERNAME_LEN];
    char     message[MESSAGE_LEN];
} message_t;

#define HISTORY_CAPACITY  128
#define HISTORY_LINE_MAX  1400
#define RL_WINDOW_SIZE    8
#define MAX_MUTED         32

typedef struct Client {
    int                socket_fd;
    struct sockaddr_in server;
    char               username[USERNAME_LEN];
    bool               running;
    bool               quiet;
    FILE              *log_file;
    char               history[HISTORY_CAPACITY][HISTORY_LINE_MAX];
    int                history_count;
    int                history_start;
    double             send_times[RL_WINDOW_SIZE];
    int                send_times_count;
    char               inbuf[4096];
    size_t             inbuf_len;

    char               muted[MAX_MUTED][USERNAME_LEN];
    int                muted_count;

    bool               tui;          // TUI enabled?
    int                tui_scroll;   // scroll offset (0 = bottom)
    int                tui_width;
    int                tui_height;
    struct termios     orig_termios; // saved terminal state for TUI
} client_t;

static const char *COLOR_RED   = "\033[31m";
static const char *COLOR_GRAY  = "\033[90m";
static const char *COLOR_GREEN = "\033[32m";
static const char *COLOR_RESET = "\033[0m";
static const char *COLOR_YELLOW = "\033[33m";

// user color palette (cyan, magenta, blue, yellow, bright cyan, bright magenta)
static const char *USER_COLORS[] = {
    "\033[36m",  // cyan
    "\033[35m",  // magenta
    "\033[34m",  // blue
    "\033[33m",  // yellow
    "\033[96m",  // bright cyan
    "\033[95m"   // bright magenta
};
static const int USER_COLORS_COUNT = 6;

static void die(const char *msg) {
    fprintf(stderr, "%s\n", msg);
    exit(1);
}

static void usage(void) {
    printf(
        "runtime commands:\n"
        "  /quit                   disconnect and exit\n"
        "  /help                   show this help\n"
        "  /list                   ask server for connected users (!list)\n"
        "  /serverhelp             ask server for commands (!help)\n"
        "  /disconnect             ask server to disconnect you (!disconnect)\n"
        "  /quiet on|off           toggle local mention alerts\n"
        "  /me ACTION              send *username ACTION* style message\n"
        "  /history [n]            print last n lines from local history (default 10)\n"
        "  /mute USER              hide messages from USER locally\n"
        "  /unmute USER            stop hiding messages from USER\n"
        "  /mutelist               show muted users\n"
    );
}

static ssize_t full_read(int fd, void *buf, size_t n) {
    size_t total = 0;
    char *p = buf;
    while (total < n) {
        ssize_t bytes = read(fd, p + total, n - total);
        if (bytes == 0) return 0;
        else if (bytes < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += (size_t)bytes;
    }
    return (ssize_t)total;
}

static int full_write(int fd, const void *buf, size_t n) {
    size_t total = 0;
    const char *p = buf;
    while (total < n) {
        ssize_t bytes = write(fd, p + total, n - total);
        if (bytes == 0) return -1;
        else if (bytes < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += (size_t)bytes;
    }
    return 0;
}

static void history_init(client_t *c) {
    c->history_count = 0;
    c->history_start = 0;
}

static void history_add(client_t *c, const char *line);


static void history_add_wrapped(client_t *c, const char *line, int wrap_w) {
    if (wrap_w < 10) wrap_w = 10;

    size_t len = strlen(line);
    size_t i = 0;

    while (i < len) {
        size_t chunk = len - i;
        if ((int)chunk > wrap_w) chunk = (size_t)wrap_w;

        // try to break on last space within chunk (nicer wrapping)
        size_t end = i + chunk;
        if (end < len) {
            size_t j = end;
            while (j > i && line[j] != ' ') j--;
            if (j > i + 10) end = j; // avoid tiny wraps
        }

        char buf[HISTORY_LINE_MAX];
        size_t outlen = end - i;
        if (outlen >= sizeof(buf)) outlen = sizeof(buf) - 1;

        // indent continuation lines slightly
        if (i == 0) {
            memcpy(buf, line + i, outlen);
            buf[outlen] = '\0';
        } else {
            snprintf(buf, sizeof(buf), "    %.*s", (int)outlen, line + i);
        }

        history_add(c, buf);

        // skip spaces at wrap point
        i = end;
        while (i < len && line[i] == ' ') i++;
    }
}


static void history_add(client_t *c, const char *line) {
    int idx;
    if (c->history_count < HISTORY_CAPACITY) {
        idx = (c->history_start + c->history_count) % HISTORY_CAPACITY;
        c->history_count++;
    } else {
        idx = c->history_start;
        c->history_start = (c->history_start + 1) % HISTORY_CAPACITY;
    }
    snprintf(c->history[idx], HISTORY_LINE_MAX, "%s", line);
    c->history[idx][HISTORY_LINE_MAX-1] = '\0';
}

static void history_print(client_t *c, int n) {
    if (c->history_count == 0) {
        printf("[client] history empty\n");
        return;
    }
    if (n <= 0 || n > c->history_count) n = c->history_count;
    int start = (c->history_start + c->history_count - n) % HISTORY_CAPACITY;
    for (int i=0;i<n;i++) {
        int idx = (start + i) % HISTORY_CAPACITY;
        printf("%s\n", c->history[idx]);
    }
}

static void log_message(client_t *c, const char *prefix, const char *line) {
    if (!c->log_file) return;
    if (!prefix) prefix = "";
    fprintf(c->log_file, "%s%s\n", prefix, line);
    fflush(c->log_file);
}

static bool is_alnum_ascii(const char *s) {
    if (!s[0]) return false;
    for (const unsigned char *p=(const unsigned char*)s; *p; ++p) {
        if (*p >= 128) return false;
        if (!isalnum(*p)) return false;
    }
    return true;
}

static void detect_username(char *dest, size_t dest_size) {
    dest[0] = '\0';
    const char *env = getenv("USER");
    if (env && *env) {
        strncpy(dest, env, dest_size-1);
        dest[dest_size-1] = '\0';
    } else {
        FILE *fp = popen("whoami","r");
        if (!fp) die("Error: failed to retrieve username");
        if (!fgets(dest, (int)dest_size, fp)) {
            pclose(fp); die("Error: failed to retrieve username");
        }
        pclose(fp);
        size_t l = strlen(dest);
        if (l>0 && dest[l-1]=='\n') dest[l-1]='\0';
    }
    if (!is_alnum_ascii(dest)) {
        fprintf(stderr,
                "Error: username '%s' is not ASCII alphanumeric.\n"
                "Server requires ASCII [A-Za-z0-9] usernames.\n", dest);
        die("Invalid username");
    }
    if (strlen(dest) >= USERNAME_LEN) dest[USERNAME_LEN-1]='\0';
}

static void parse_args(int argc, char **argv, client_t *c,
                       char **log_path, bool *nick_override,
                       bool *use_tui) {
    memset(c,0,sizeof(*c));
    c->server.sin_family = AF_INET;
    c->server.sin_port = htons(DEFAULT_PORT);
    *log_path=NULL;
    *nick_override=false;
    *use_tui = false;
    int addr_set=0;
    for (int i=1;i<argc;i++){
        if (!strcmp(argv[i],"-h") || !strcmp(argv[i],"--help")) {
            usage();
            exit(0);
        } else if (!strcmp(argv[i],"--ip")) {
            if (i+1>=argc) die("Error: missing IP");
            int ok = inet_pton(AF_INET, argv[++i], &c->server.sin_addr);
            if (ok<=0) die("Error: invalid IP");
            addr_set=1;
        } else if (!strcmp(argv[i],"--port")) {
            if (i+1>=argc) die("Error: missing port");
            int port = atoi(argv[++i]);
            if (port<1 || port>65535) die("Error: invalid port");
            c->server.sin_port = htons((uint16_t)port);
        } else if (!strcmp(argv[i],"--log")) {
            if (i+1>=argc) die("Error: missing log file");
            *log_path = argv[++i];
        } else if (!strcmp(argv[i],"--quiet")) {
            c->quiet = true;
        } else if (!strcmp(argv[i],"--nick")) {
            if (i+1>=argc) die("Error: missing nickname");
            const char *nick = argv[++i];
            if (!is_alnum_ascii(nick)) die("Error: nickname must be ASCII alphanumeric");
            strncpy(c->username,nick,USERNAME_LEN-1);
            c->username[USERNAME_LEN-1]='\0';
            *nick_override=true;
        } else if (!strcmp(argv[i],"--domain")) {
            if (i+1 >= argc) die("Error: missing domain name");
            const char *hostname = argv[++i];

            struct addrinfo hints;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;       // IPv4 only
            hints.ai_socktype = SOCK_STREAM;

            struct addrinfo *result;
            int err = getaddrinfo(hostname, NULL, &hints, &result);
            if (err != 0) {
                fprintf(stderr, "Error resolving domain '%s': %s\n",
                        hostname, gai_strerror(err));
                exit(1);
            }

            struct sockaddr_in *addr = (struct sockaddr_in *) result->ai_addr;
            c->server.sin_addr = addr->sin_addr;
            freeaddrinfo(result);

            addr_set = 1;

            printf("[client] Resolved domain '%s' -> %s\n",
                   hostname, inet_ntoa(c->server.sin_addr));
        } else if (!strcmp(argv[i],"--tui")) {
            *use_tui = true;
        } else {
            die("Error: unknown argument");
        }
    }
    if (!addr_set) {
        int ok = inet_pton(AF_INET, DEFAULT_IP, &c->server.sin_addr);
        if (ok<=0) die("Error: failed to set default IP");
    }
}

static void format_timestamp(uint32_t net_ts, char *buf, size_t bufsize) {
    time_t raw = (time_t)ntohl(net_ts);
    struct tm *info = localtime(&raw);
    if (info) strftime(buf,bufsize,"%Y-%m-%d %H:%M:%S", info);
    else snprintf(buf,bufsize,"unknown");
}

// ----- mute helpers -----

static bool is_muted(client_t *c, const char *user) {
    if (strcmp(user, "SYSTEM") == 0) return false;
    for (int i = 0; i < c->muted_count; i++) {
        if (strncmp(c->muted[i], user, USERNAME_LEN) == 0) {
            return true;
        }
    }
    return false;
}

static void print_system_line(client_t *c, const char *tag, const char *text); // fwd
// ANSI helpers (forward decls)
static int  ansi_visible_len(const char *s);
static void ansi_truncate(const char *src, char *dst, int max_vis);


static void mute_user(client_t *c, const char *user) {
    if (!user[0]) {
        print_system_line(c, "CLIENT", "usage: /mute USER");
        return;
    }
    if (!is_alnum_ascii(user)) {
        print_system_line(c, "CLIENT", "Error: USER must be ASCII alphanumeric");
        return;
    }
    if (strncmp(user, c->username, USERNAME_LEN) == 0) {
        print_system_line(c, "CLIENT", "You cannot mute yourself");
        return;
    }
    if (is_muted(c, user)) {
        char buf[128];
        snprintf(buf,sizeof(buf),"%s is already muted", user);
        print_system_line(c,"CLIENT",buf);
        return;
    }
    if (c->muted_count >= MAX_MUTED) {
        char buf[128];
        snprintf(buf,sizeof(buf),"mute list full (max %d)", MAX_MUTED);
        print_system_line(c,"CLIENT",buf);
        return;
    }
    strncpy(c->muted[c->muted_count], user, USERNAME_LEN - 1);
    c->muted[c->muted_count][USERNAME_LEN - 1] = '\0';
    c->muted_count++;
    char buf[128];
    snprintf(buf,sizeof(buf),"Muted %s", user);
    print_system_line(c,"CLIENT",buf);
}

static void unmute_user(client_t *c, const char *user) {
    if (!user[0]) {
        print_system_line(c, "CLIENT", "usage: /unmute USER");
        return;
    }
    for (int i = 0; i < c->muted_count; i++) {
        if (strncmp(c->muted[i], user, USERNAME_LEN) == 0) {
            for (int j = i + 1; j < c->muted_count; j++) {
                memcpy(c->muted[j-1], c->muted[j], USERNAME_LEN);
            }
            c->muted_count--;
            char buf[128];
            snprintf(buf,sizeof(buf),"Unmuted %s", user);
            print_system_line(c,"CLIENT",buf);
            return;
        }
    }
    char buf[128];
    snprintf(buf,sizeof(buf),"%s was not muted", user);
    print_system_line(c,"CLIENT",buf);
}

static void print_mutelist(client_t *c) {
    if (c->muted_count == 0) {
        print_system_line(c,"CLIENT","mute list empty");
        return;
    }
    char buf[HISTORY_LINE_MAX];
    snprintf(buf,sizeof(buf),"muted users (%d): ", c->muted_count);
    size_t len = strlen(buf);
    for (int i = 0; i < c->muted_count; i++) {
        if (len + strlen(c->muted[i]) + 3 >= sizeof(buf)) break;
        if (i>0) {
            buf[len++] = ',';
            buf[len++] = ' ';
        }
        strcpy(buf+len, c->muted[i]);
        len += strlen(c->muted[i]);
    }
    buf[len] = '\0';
    print_system_line(c,"CLIENT",buf);
}

// ----- color helpers -----

static const char *color_for_username(client_t *c, const char *user) {
    if (strcmp(user, "SYSTEM") == 0) return COLOR_GRAY;
    if (strncmp(user, c->username, USERNAME_LEN) == 0) return COLOR_GREEN;

    unsigned int h = 0;
    for (const unsigned char *p = (const unsigned char *)user; *p; ++p) {
        h = h * 131 + *p;
    }
    int idx = (int)(h % USER_COLORS_COUNT);
    return USER_COLORS[idx];
}

// ----- TUI helpers -----

static void tui_update_size(client_t *c) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        c->tui_width  = ws.ws_col > 0 ? ws.ws_col : 80;
        c->tui_height = ws.ws_row > 0 ? ws.ws_row : 24;
    } else {
        c->tui_width  = 80;
        c->tui_height = 24;
    }
}

static void tui_enter(client_t *c) {
    // save termios and switch to raw, no-echo mode
    if (tcgetattr(STDIN_FILENO, &c->orig_termios) == -1) {
        perror("tcgetattr");
        // continue anyway
    } else {
        struct termios raw = c->orig_termios;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_cc[VMIN]  = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == -1) {
            perror("tcsetattr");
        }
    }
    // alternate screen buffer
    printf("\033[?1049h");
    // hide cursor
    printf("\033[?25l");
    fflush(stdout);
}

static void tui_leave(client_t *c) {
    // restore termios
    tcsetattr(STDIN_FILENO, TCSANOW, &c->orig_termios);
    // show cursor, leave alt screen
    printf("\033[?25h");
    printf("\033[?1049l");
    fflush(stdout);
}

// Copy src into dst but skip the first `skip_cols` visible columns (ANSI-aware).
// Preserves escape sequences so colors don't break.
static void ansi_drop_cols(const char *src, int skip_cols, char *dst, size_t dstsz) {
    int vis = 0;
    size_t out = 0;

    for (size_t i = 0; src[i] && out + 1 < dstsz; ) {
        unsigned char ch = (unsigned char)src[i];

        // ANSI escape sequence: ESC [...]
        if (ch == 0x1b && src[i+1] == '[') {
            // Copy the whole escape sequence regardless of skip_cols (keeps state correct)
            size_t j = i;
            while (src[j] && out + 1 < dstsz) {
                dst[out++] = src[j];
                if (src[j] == 'm') { j++; break; }
                j++;
            }
            i = j;
            continue;
        }

        // Visible char
        if (vis >= skip_cols) {
            dst[out++] = src[i];
        }
        vis++;
        i++;
    }

    dst[out] = '\0';
}

// Wrap a colored (ANSI) line by visible width, pushing multiple lines into history.
static void history_add_wrapped_ansi(client_t *c, const char *line, int wrap_w) {
    if (wrap_w < 10) wrap_w = 10;

    char rest[HISTORY_LINE_MAX];
    snprintf(rest, sizeof(rest), "%s", line);

    int first = 1;
    while (rest[0]) {
        int prev_vis = ansi_visible_len(rest);

        char chunk[HISTORY_LINE_MAX];
        ansi_truncate(rest, chunk, wrap_w);

        if (!first) {
            char indented[HISTORY_LINE_MAX];
            snprintf(indented, sizeof(indented), "    %s", chunk);
            history_add(c, indented);
        } else {
            history_add(c, chunk);
            first = 0;
        }

        int used = ansi_visible_len(chunk);
        if (used <= 0) break;

        char next[HISTORY_LINE_MAX];
        ansi_drop_cols(rest, used, next, sizeof(next));

        // drop one leading visible space after wrap
        if (next[0] == ' ') {
            char tmp[HISTORY_LINE_MAX];
            ansi_drop_cols(next, 1, tmp, sizeof(tmp));
            snprintf(next, sizeof(next), "%s", tmp);
        }

        int next_vis = ansi_visible_len(next);
        if (next_vis <= 0) break;


        // stop only if we didn't reduce visible content
        if (next_vis >= prev_vis) {
            break;
        }

        snprintf(rest, sizeof(rest), "%s", next);
    }
}



static void ansi_truncate(const char *src, char *dst, int max_vis){
    const unsigned char *p = (const unsigned char *)src;
    char *q = dst;
    int vis = 0;

    while (*p && vis < max_vis) {
        if (*p == '\033' && p[1] == '[') {
            // Copy full escape sequence
            *q++ = *p++;      // ESC
            *q++ = *p++;      // '['
            while (*p && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) {
                *q++ = *p++;
            }
            if (*p) {
                *q++ = *p++;  // final letter
            }
        } else {
            // Visible character
            *q++ = *p++;
            vis++;
        }
    }

    *q = '\0';
}

// Count visible characters, ignoring ANSI escape sequences like "\033[32m"
static int ansi_visible_len(const char *s) {
    int len = 0;
    const unsigned char *p = (const unsigned char *)s;

    while (*p) {
        if (*p == '\033' && p[1] == '[') {
            // Skip CSI sequence: ESC [ ... letter
            p += 2;
            while (*p && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) {
                p++;
            }
            if (*p) p++;   // skip final letter
        } else if (*p == '\a') {
            // Bell – no visible width
            p++;
        } else {
            len++;
            p++;
        }
    }
    return len;
}



// Helper: draw a single header line inside a | box |, left-aligned with padding
// Centered header line inside | box |
// Centered header line inside | box |, aware of ANSI color codes
static void tui_header_line(int w, const char *content) {
    int inner = w - 2;          // space between the vertical borders
    if (inner < 1) inner = 1;

    int raw_len = (int)strlen(content);
    int vis_len = ansi_visible_len(content);
    if (vis_len > inner) vis_len = inner;

    int pad_left  = (inner - vis_len) / 2;
    int pad_right = inner - vis_len - pad_left;
    if (pad_left  < 0) pad_left  = 0;
    if (pad_right < 0) pad_right = 0;

    putchar('|');
    for (int i = 0; i < pad_left; i++) putchar(' ');
    // print full string (including ANSI codes)
    fwrite(content, 1, raw_len, stdout);
    for (int i = 0; i < pad_right; i++) putchar(' ');
    putchar('|');
    printf("\033[K\n");
}

static void msleep(int ms) {
    struct timespec ts;
    ts.tv_sec  = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}


static void tui_vault_intro(void) {
    // Clear screen and move cursor home
    printf("\033[H\033[2J");
    fflush(stdout);

    const char *lines[] = {
        ">>> INITIALIZING VAULT DOOR 13...",
        ">>> HYDRAULIC PRESSURE: OK",
        ">>> BOLTS DISENGAGED",
        ">>> OPENING...",
    };
    int count = (int)(sizeof(lines) / sizeof(lines[0]));

    for (int i = 0; i < count; i++) {
        printf("%s\n", lines[i]);
        fflush(stdout);
        msleep(250);  // 0.25s between lines
    }

    msleep(500);  // short pause before TUI draws
}


static void tui_draw(client_t *c) {
    if (!c->tui) return;

    tui_update_size(c);
    int w = c->tui_width;
    int h = c->tui_height;
    if (h < 12 || w < 50) return; // too small to draw nicely

    // Layout:
    // - Header: border + 5 banner + info + hint + border
    // - Message area (with optional sidebar)
    // - Footer: bottom border + status + input
    const int header_static = 10;
    const int footer_static = 3;
    int msg_lines = h - header_static - footer_static;
    if (msg_lines < 1) msg_lines = 1;

    int sidebar_w = (w >= 80) ? 20 : 0;

    // message rows reserved for sidebar labels
    int reserved_rows = (sidebar_w > 0) ? 3 : 0;
    int msg_rows_avail = msg_lines - reserved_rows;
    if (msg_rows_avail < 1) {
        reserved_rows = 0;
        msg_rows_avail = msg_lines;
    }

    // clear, move home
    printf("\033[H\033[2J");
    printf("\033[32m"); // nuclear green

    #define DRAW_FULL_BORDER(ch)              \
        do {                                  \
            putchar(ch);                      \
            for (int i = 0; i < w - 2; i++)   \
                putchar('-');                 \
            putchar(ch);                      \
            printf("\033[K\n");               \
        } while (0)

    // ───────── HEADER ─────────
    DRAW_FULL_BORDER('+');

    // You can keep your custom big MYCORD ASCII here if you like,
    // or use these simple lines:
    tui_header_line(w, " __  __   __   __   ____    ___    ____    ____  ");
    tui_header_line(w, "|  \\/  |  \\ \\ / /  / ___|  / _ \\  |  _ \\  |  _ \\ ");
    tui_header_line(w, "| |\\/| |   \\ V /  | |     | | | | | |_) | | | | |");
    tui_header_line(w, "| |  | |    | |   | |___  | |_| | |  _ <  | |_| |");
    tui_header_line(w, "|_|  |_|    |_|    \\____|  \\___/  |_| \\_\\ |____/ ");

    // Vault-Tec tag line, aligned to the MYCORD logo
    {
        const char *tag = "\033[33m[VAULT-TEC APPROVED]\033[32m";
        int inner = w - 2;                   // space between the outer '|'
        int logo_width = 49;                 // width of the ASCII logo line
        int tag_vis   = ansi_visible_len(tag);
        if (tag_vis > inner) tag_vis = inner;

        // padding on the left for the logo when it is centered
        int logo_pad = (inner - logo_width) / 2;
        if (logo_pad < 0) logo_pad = 0;

        // put tag just to the right of the logo, with 1 space gap
        int tag_start = logo_pad + logo_width + 1;

        // if that would run off the edge, clamp it to the right
        if (tag_start + tag_vis > inner) {
            tag_start = inner - tag_vis;
            if (tag_start < 0) tag_start = 0;
        }

        putchar('|');

        // spaces before the tag
        for (int i = 0; i < tag_start; i++) {
            putchar(' ');
        }

        // the colored tag
        fputs(tag, stdout);

        // pad the rest of the line
        int printed = tag_start + tag_vis;
        while (printed < inner) {
            putchar(' ');
            printed++;
        }

        putchar('|');
        printf("\033[K\n");
    }


    {
        char info[256];
        snprintf(
            info, sizeof(info),
            "\033[36mMYCORD TERMINAL v7.4\033[32m  |   USER: \033[92m%s\033[32m   |   STATUS: \033[92mONLINE\033[32m",
            c->username
        );
        tui_header_line(w, info);
    }

    tui_header_line(
        w,
        "[ CONTROLS ]  /help   /quit   /list   /mutelist   |   ARROWS: scroll history"
    );

    DRAW_FULL_BORDER('+');

    // ───────── MESSAGE WINDOW ─────────

    int total = c->history_count;
    int visible = total;
    if (visible > msg_rows_avail) visible = msg_rows_avail;

    int max_scroll = 0;
    if (total > msg_rows_avail) max_scroll = total - msg_rows_avail;
    if (c->tui_scroll > max_scroll) c->tui_scroll = max_scroll;
    if (c->tui_scroll < 0)          c->tui_scroll = 0;

    int start_index = c->history_start;
    if (total > msg_rows_avail) {
        int offset_from_oldest = total - msg_rows_avail - c->tui_scroll;
        start_index = (c->history_start + offset_from_oldest) % HISTORY_CAPACITY;
    }

    for (int row = 0; row < msg_lines; row++) {
        putchar('|');

        // Sidebar block
        if (sidebar_w > 0) {
            char sidebuf[64];
            sidebuf[0] = '\0';

            if (row == 0) {
                snprintf(sidebuf, sizeof(sidebuf), "CHANNELS");
            } else if (row == 1) {
                snprintf(sidebuf, sizeof(sidebuf), "#general");
            } else if (row == 2) {
                snprintf(sidebuf, sizeof(sidebuf), "(only one channel)");
            }

            int inner = sidebar_w;
            int slen  = (int)strlen(sidebuf);
            int printed = 0;

            if (inner > 0) {
                putchar(' ');  // leading space inside sidebar
                printed = 1;
            }

            if (slen > 0 && printed < inner) {
                int to_print = slen;
                if (printed + to_print > inner) {
                    to_print = inner - printed;
                }
                fwrite(sidebuf, 1, to_print, stdout);
                printed += to_print;
            }

            while (printed < inner) {
                putchar(' ');
                printed++;
            }

            putchar('|'); // sidebar separator
        }


        // Message area width
        int msg_inner = (sidebar_w > 0)
                        ? (w - sidebar_w - 3)
                        : (w - 2);
        if (msg_inner < 1) msg_inner = 1;

        // Which message row is this (after reserved_rows)?
        int logical_row = row - reserved_rows;

        if (logical_row >= 0 && logical_row < visible && total > 0) {
            int idx = (start_index + logical_row) % HISTORY_CAPACITY;
            const char *src = c->history[idx];

            int vis_len = ansi_visible_len(src);   // visible width of message
            int printed_cols = 0;

            // Leading space before message text
            if (msg_inner > 0) {
                putchar(' ');
                printed_cols = 1;
            }

            // Print the full message (including ANSI escape codes)
            int max_vis = msg_inner - 1;
            char outbuf[HISTORY_LINE_MAX];
            ansi_truncate(src, outbuf, max_vis);
            fputs(outbuf, stdout);
            printed_cols += ansi_visible_len(outbuf);

            // Pad the remainder of the line so the right '|' aligns
            while (printed_cols < msg_inner) {
                putchar(' ');
                printed_cols++;
            }
        } else {
            // Empty line in the message area
            for (int i = 0; i < msg_inner; i++) {
                putchar(' ');
            }
        }

        putchar('|');
        printf("\033[K\n");
    }


    // bottom message border
    DRAW_FULL_BORDER('+');

    // ───────── FOOTER ─────────

    {
        char status[1024];
        snprintf(
            status, sizeof(status),
            "| MODE: \033[92mTUI\033[32m  |  MUTED: %d  |  QUIET: %s  |  SCROLL OFFSET: %d  |",
            c->muted_count,
            c->quiet ? "ON" : "OFF",
            c->tui_scroll
        );
        if ((int)strlen(status) > w - 1) status[w - 1] = '\0';
        printf("%s\033[K\n", status);
    }

    const char *prompt = "> ";
    putchar('|');
    printf(" %s", prompt);
    fwrite(c->inbuf, 1, c->inbuf_len, stdout);
    printf("\033[K");
    putchar('|');
    printf("\033[K");

    int input_row = h;
    int input_col = 3 + (int)c->inbuf_len;
    if (input_col < 1) input_col = 1;
    if (input_col > w) input_col = w;
    printf("\033[%d;%dH", input_row, input_col);

    fflush(stdout);

    #undef DRAW_FULL_BORDER
}





// ----- printing (non-TUI + TUI aware) -----

static void print_system_line(client_t *c, const char *tag, const char *text) {
    const char *color = c->tui ? COLOR_YELLOW : COLOR_GRAY;  // TUI = yellow, normal = gray

    char line[HISTORY_LINE_MAX];
    snprintf(line, sizeof(line), "%s[%s]%s %s", color, tag, COLOR_RESET, text);

    if (c->tui) {
        tui_update_size(c);
        int w = c->tui_width;
        int sidebar_w = (w >= 80) ? 20 : 0;
        int msg_inner = (sidebar_w > 0) ? (w - sidebar_w - 3) : (w - 2);
        int wrap_w = msg_inner - 1;

        history_add_wrapped_ansi(c, line, wrap_w);
        log_message(c, "[SYSTEM] ", line);
        tui_draw(c);
    } else {
        history_add(c, line);
        log_message(c, "[SYSTEM] ", line);
        printf("%s\n", line);
    }

}

static void history_add_line_tui_aware(client_t *c, const char *line) {
    if (!c->tui) {
        history_add(c, line);
        return;
    }
    tui_update_size(c);
    int w = c->tui_width;
    int sidebar_w = (w >= 80) ? 20 : 0;

    // MUST match tui_draw's msg_inner math
    int msg_inner = (sidebar_w > 0) ? (w - sidebar_w - 3) : (w - 2);

    // you print a leading space before the message, so wrap to msg_inner - 1
    int wrap_w = msg_inner - 1;
    history_add_wrapped_ansi(c, line, wrap_w);
}


static void print_chat_message(client_t *c, const message_t *msg) {
    if (is_muted(c, msg->username)) {
        // still received, just not shown
        return;
    }

    char timebuf[32];
    format_timestamp(msg->timestamp,timebuf,sizeof(timebuf));
    char line[HISTORY_LINE_MAX];

    const char *name_color = color_for_username(c, msg->username);

    if (c->quiet || c->username[0]=='\0') {
        snprintf(line,sizeof(line),"[%s] %s%s%s: %s",
                 timebuf, name_color, msg->username, COLOR_RESET, msg->message);
        history_add_line_tui_aware(c, line);

        log_message(c,"",line);
        if (c->tui) {
            tui_draw(c);
        } else {
            printf("%s\n",line);
        }
        return;
    }

    char mention[1+USERNAME_LEN];
    mention[0]='@';
    strncpy(mention+1,c->username,sizeof(mention)-2);
    mention[sizeof(mention)-1]='\0';

    const char *src = msg->message;
    const char *pos = strstr(src, mention);
    if (!pos) {
        snprintf(line,sizeof(line),"[%s] %s%s%s: %s",
                 timebuf, name_color, msg->username, COLOR_RESET, msg->message);
        history_add_line_tui_aware(c, line);
        log_message(c,"",line);
        if (c->tui) {
            tui_draw(c);
        } else {
            printf("%s\n",line);
        }
        return;
    }

    char body[MESSAGE_LEN+128]={0};
    size_t out_idx=0;
    while (pos) {
        size_t chunk = (size_t)(pos-src);
        if (out_idx+chunk>=sizeof(body)) break;
        memcpy(body+out_idx,src,chunk);
        out_idx+=chunk;

        const char *bell="\a";
        size_t bell_len=strlen(bell);
        const char *red = COLOR_RED;
        const char *reset = COLOR_RESET;
        size_t red_len=strlen(red);
        size_t reset_len=strlen(reset);
        size_t m_len=strlen(mention);
        if (out_idx+bell_len+red_len+reset_len+m_len>=sizeof(body)) break;
        memcpy(body+out_idx,bell,bell_len); out_idx+=bell_len;
        memcpy(body+out_idx,red,red_len); out_idx+=red_len;
        memcpy(body+out_idx,mention,m_len); out_idx+=m_len;
        memcpy(body+out_idx,reset,reset_len); out_idx+=reset_len;

        src = pos + m_len;
        pos = strstr(src, mention);
    }
    size_t remain = strlen(src);
    if (out_idx+remain<sizeof(body)) {
        memcpy(body+out_idx,src,remain);
        body[out_idx+remain]='\0';
    } else {
        snprintf(body,sizeof(body),"%s",msg->message);
    }

    snprintf(line,sizeof(line),"[%s] %s%s%s: %s",
             timebuf, name_color, msg->username, COLOR_RESET, body);
    history_add_line_tui_aware(c, line);
    log_message(c,"",line);
    if (c->tui) {
        tui_draw(c);
    } else {
        printf("%s\n",line);
    }
}

// ----- rate limiting -----

static bool would_exceed_server_rate_limit(client_t *c) {
    struct timeval tv;
    gettimeofday(&tv,NULL);
    double t = tv.tv_sec + tv.tv_usec/1e6;
    double tmp[RL_WINDOW_SIZE];
    int newc=0;
    for (int i=0;i<c->send_times_count;i++){
        if (t - c->send_times[i] < 1.0){
            if (newc<RL_WINDOW_SIZE) tmp[newc++]=c->send_times[i];
        }
    }
    memcpy(c->send_times,tmp,newc*sizeof(double));
    c->send_times_count=newc;
    if (c->send_times_count>=5) return true;
    if (c->send_times_count<RL_WINDOW_SIZE) c->send_times[c->send_times_count++]=t;
    return false;
}

// ----- sending -----

static int send_chat_text(client_t *c, const char *input) {
    if (!input || !input[0]) {
        print_system_line(c,"CLIENT","Error: messages must not be empty");
        return -1;
    }
    size_t len = strlen(input);
    if (len >= MESSAGE_LEN) {
        print_system_line(c,"CLIENT","Error: message too long");
        return -1;
    }
    char norm[MESSAGE_LEN];
    bool replaced=false;
    for (size_t i=0;i<len;i++){
        unsigned char ch=input[i];
        if (ch=='\n'){
            print_system_line(c,"CLIENT","Error: messages must not contain newlines");
            return -1;
        }
        if (ch<32 || ch>126){ norm[i]='?'; replaced=true; }
        else norm[i]= (char)ch;
    }
    norm[len]='\0';
    if (replaced) {
        print_system_line(c,"CLIENT","Warning: non-ASCII/control chars replaced with '?'");
    }
    if (would_exceed_server_rate_limit(c)){
        print_system_line(c,"CLIENT","Warning: would exceed server rate limit (>5 msgs/s). Not sent.");
        return -1;
    }
    message_t msg;
    memset(&msg,0,sizeof(msg));
    msg.type = htonl(MSG_MESSAGE_SEND);
    msg.timestamp = htonl((uint32_t)time(NULL));
    strncpy(msg.username,c->username,USERNAME_LEN-1);
    strncpy(msg.message,norm,MESSAGE_LEN-1);
    if (full_write(c->socket_fd,&msg,sizeof(msg))<0) {
        print_system_line(c,"CLIENT","Error: failed to send to server");
        c->running=false;
        return -1;
    }
    return 0;
}

// ----- commands -----

static bool handle_client_command(client_t *c, char *line) {
    if (strcmp(line,"/quit")==0) {
        c->running=false;
        return true;
    }
    if (strcmp(line,"/help")==0) {
        if (c->tui) {
            print_system_line(c,"CLIENT",
                "Commands: /quit, /list, /serverhelp, /disconnect, /quiet on|off, /me, /history [n], /mute, /unmute, /mutelist");
        } else {
            usage();
        }
        return true;
    }
    if (strcmp(line,"/s.p.e.c.i.a.l")==0) {
        // Vault-Tec SPECIAL analysis (static values or you can randomize)
        print_system_line(c, "SPECIAL", "Vault-Tec SPECIAL Analysis:");
        print_system_line(c, "SPECIAL", "  Strength:     4");
        print_system_line(c, "SPECIAL", "  Perception:   5");
        print_system_line(c, "SPECIAL", "  Endurance:    6");
        print_system_line(c, "SPECIAL", "  Charisma:     3");
        print_system_line(c, "SPECIAL", "  Intelligence: 9");
        print_system_line(c, "SPECIAL", "  Agility:      5");
        print_system_line(c, "SPECIAL", "  Luck:         7");
        return true;
    }

    if (strcmp(line,"/nukacola")==0) {
        print_system_line(
            c,
            "NUKA-COLA",
            "You crack open an ice-cold Nuka-Cola Quantum. +1 Agility, +1 Luck!"
        );
        return true;
    }

    if (strcmp(line, "/whatwillcletmedo") == 0){
          print_system_line(
            c,
            "DEVIC",
            "C will let you do anything ... anything."
        );
        return true;
    }

    if (strncmp(line,"/quiet ",7)==0) {
        const char *arg = line+7;
        if (!strcmp(arg,"on")) {
            c->quiet=true;
            print_system_line(c,"CLIENT","quiet mode enabled");
        } else if (!strcmp(arg,"off")) {
            c->quiet=false;
            print_system_line(c,"CLIENT","quiet mode disabled");
        } else {
            print_system_line(c,"CLIENT","usage: /quiet on|off");
        }
        return true;
    }
    if (strncmp(line,"/history",8)==0) {
        int n=10;
        if (strlen(line)>8) {
            const char *arg=line+8;
            while (*arg==' ') arg++;
            if (*arg) {
                int val = atoi(arg);
                if (val>0) n=val;
            }
        }
        if (c->tui) {
            // just adjust scroll to show older messages in TUI
            c->tui_scroll = (c->history_count > n) ? (c->history_count - n) : 0;
            tui_draw(c);
        } else {
            history_print(c,n);
        }
        return true;
    }
    if (strncmp(line,"/me ",4)==0) {
        const char *action = line+4;
        if (*action=='\0') {
            print_system_line(c,"CLIENT","usage: /me ACTION");
            return true;
        }
        char buf[MESSAGE_LEN];
        snprintf(buf,sizeof(buf),"*%s %s*", c->username, action);
        send_chat_text(c,buf);
        return true;
    }
    if (strcmp(line,"/list")==0) {
        send_chat_text(c,"!list");
        return true;
    }
    if (strcmp(line,"/serverhelp")==0) {
        send_chat_text(c,"!help");
        return true;
    }
    if (strcmp(line,"/disconnect")==0) {
        send_chat_text(c,"!disconnect");
        return true;
    }
    if (strncmp(line,"/mute ",6)==0) {
        const char *user = line + 6;
        while (*user == ' ') user++;
        mute_user(c, user);
        return true;
    }
    if (strncmp(line,"/unmute ",8)==0) {
        const char *user = line + 8;
        while (*user == ' ') user++;
        unmute_user(c, user);
        return true;
    }
    if (strcmp(line,"/mutelist")==0) {
        print_mutelist(c);
        return true;
    }

    print_system_line(c,"CLIENT","unknown command. try /help");
    return true;
}

// ----- non-TUI main loop (original behavior) -----

static void run_cli_client(client_t *client) {
    printf("%s[client]%s Connected as '%s'. Type /help for commands.\n",
           COLOR_GREEN, COLOR_RESET, client->username);

    client->running=true;
    int stdin_fd = STDIN_FILENO;
    client->inbuf_len=0;

    while (client->running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(stdin_fd,&rfds);
        FD_SET(client->socket_fd,&rfds);
        int maxfd = (stdin_fd>client->socket_fd? stdin_fd: client->socket_fd)+1;
        int rv = select(maxfd,&rfds,NULL,NULL,NULL);
        if (rv<0){
            if (errno==EINTR) {
                if (g_exit_requested) break;
                continue;
            }
            perror("[client] select");
            break;
        }
        if (FD_ISSET(client->socket_fd,&rfds)) {
            message_t msg;
            ssize_t n = full_read(client->socket_fd,&msg,sizeof(msg));
            if (n<=0){
                print_system_line(client,"INFO","Server closed the connection");
                client->running=false;
                break;
            }
            uint32_t type = ntohl(msg.type);
            if (type==MSG_MESSAGE_RECV) print_chat_message(client,&msg);
            else if (type==MSG_SYSTEM) print_system_line(client,"SYSTEM",msg.message);
            else if (type==MSG_DISCONNECT){
                print_system_line(client,"DISCONNECT",msg.message);
                client->running=false;
                break;
            }
        }
        if (!client->running) break;
        if (FD_ISSET(stdin_fd,&rfds)) {
            char buf[256];
            ssize_t n = read(stdin_fd,buf,sizeof(buf));
            if (n<=0){
                client->running=false;
                break;
            }
            for (ssize_t i=0;i<n;i++){
                char ch = buf[i];
                if (ch=='\n'){
                    client->inbuf[client->inbuf_len]='\0';
                    if (client->inbuf_len>0){
                        if (client->inbuf[0]=='/'){
                            handle_client_command(client,client->inbuf);
                        } else {
                            send_chat_text(client,client->inbuf);
                        }
                    }
                    client->inbuf_len=0;
                } else {
                    if (client->inbuf_len+1 < sizeof(client->inbuf)){
                        client->inbuf[client->inbuf_len++]=ch;
                    }
                }
            }
        }
    }
}

static void send_logout(client_t *c) {
    message_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = htonl(MSG_LOGOUT);
    msg.timestamp = htonl((uint32_t)time(NULL));
    strncpy(msg.username, c->username, USERNAME_LEN-1);
    full_write(c->socket_fd, &msg, sizeof(msg));
}


// ----- TUI main loop -----

static void run_tui_client(client_t *c) {
    c->tui = true;
    c->tui_scroll = 0;
    c->inbuf_len = 0;

    tui_enter(c);
    
    // Fallout-style intro when using TUI
    tui_vault_intro();

    tui_draw(c);

    c->running = true;
    int stdin_fd = STDIN_FILENO;

    while (c->running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(stdin_fd,&rfds);
        FD_SET(c->socket_fd,&rfds);
        int maxfd = (stdin_fd>c->socket_fd? stdin_fd: c->socket_fd)+1;
        int rv = select(maxfd,&rfds,NULL,NULL,NULL);
        if (rv<0) {
            if (errno==EINTR){
                if (g_exit_requested) break;
                continue;
            };
            perror("[client] select");
            break;
        }
        if (FD_ISSET(c->socket_fd,&rfds)) {
            message_t msg;
            ssize_t sn = full_read(c->socket_fd,&msg,sizeof(msg));
           
            if (sn <= 0) {
                print_system_line(c, "INFO", "Server closed the connection");
                c->running = false;
                break;
            }

            uint32_t type = ntohl(msg.type);
            if (type==MSG_MESSAGE_RECV) print_chat_message(c,&msg);
            else if (type==MSG_SYSTEM) print_system_line(c,"SYSTEM",msg.message);
            else if (type==MSG_DISCONNECT){
                print_system_line(c,"DISCONNECT",msg.message);
                c->running=false;
                break;
            }
        }
        if (!c->running) break;
        if (FD_ISSET(stdin_fd,&rfds)) {
            char buf[64];
            ssize_t in_n = read(stdin_fd, buf, sizeof(buf));

            if (in_n == 0) {                 // true EOF (stdin closed)
                send_logout(c);              // optional but nice
                c->running = false;
                break;
            }
            if (in_n < 0) {
                if (errno == EINTR) continue;
                c->running = false;
                break;
            }

            for (ssize_t i=0;i<in_n;i++) {
                unsigned char ch = (unsigned char)buf[i];

                // Ctrl-D (EOT) in raw mode: treat as quit
                if (ch == 0x04) {
                    send_logout(c);
                    c->running = false;
                    break;
                }


                // handle arrow keys: ESC [ A/B
                if (ch == 0x1b && i+2 < in_n && buf[i+1]=='[') {
                    char code = buf[i+2];
                    if (code == 'A') { // up
                        c->tui_scroll++;
                        tui_draw(c);
                        i += 2;
                        continue;
                    } else if (code == 'B') { // down
                        if (c->tui_scroll > 0) c->tui_scroll--;
                        tui_draw(c);
                        i += 2;
                        continue;
                    }
                }

                if (ch == '\r' || ch == '\n') {
                    c->inbuf[c->inbuf_len] = '\0';
                    if (c->inbuf_len > 0) {
                        if (c->inbuf[0] == '/') {
                            handle_client_command(c, c->inbuf);
                        } else {
                            send_chat_text(c, c->inbuf);
                        }
                    }
                    c->inbuf_len = 0;
                    tui_draw(c);
                } else if (ch == 0x7f || ch == 0x08) { // backspace
                    if (c->inbuf_len > 0) {
                        c->inbuf_len--;
                        tui_draw(c);
                    }
                } else if (ch >= 32 && ch < 127) {
                    if (c->inbuf_len + 1 < sizeof(c->inbuf)) {
                        c->inbuf[c->inbuf_len++] = (char)ch;
                        tui_draw(c);
                    }
                }
            }
        }
    }

    tui_leave(c);
}

// ----- main ----- 

int main(int argc, char **argv){
    client_t client;
    char *log_path=NULL;
    bool nick_override=false;
    bool use_tui=false;

    parse_args(argc,argv,&client,&log_path,&nick_override,&use_tui);
    if (!nick_override) detect_username(client.username,sizeof(client.username));
    history_init(&client);
    client.muted_count = 0;
    client.tui = false;

     // install SIGINT handler
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);

    if (log_path) {
        client.log_file = fopen(log_path,"a");
        if (!client.log_file) perror("[client] log open failed");
    }

    client.socket_fd = socket(AF_INET, SOCK_STREAM,0);
    if (client.socket_fd<0) die("Error: could not create socket");
    if (connect(client.socket_fd,(struct sockaddr*)&client.server,sizeof(client.server))!=0)
        die("Error: could not connect");

    // send LOGIN
    message_t login;
    memset(&login,0,sizeof(login));
    login.type = htonl(MSG_LOGIN);
    login.timestamp = htonl((uint32_t)time(NULL));
    strncpy(login.username,client.username,USERNAME_LEN-1);
    full_write(client.socket_fd,&login,sizeof(login));

    if (use_tui) {
        run_tui_client(&client);
    } else {
        run_cli_client(&client);
    }

    close(client.socket_fd);
    if (client.log_file) fclose(client.log_file);
    return 0;
}
