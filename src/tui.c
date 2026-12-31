#define NCURSES_WIDECHAR 1

#include <ncursesw/ncurses.h>
#include <locale.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>
#include <vterm.h>
#include <wchar.h>

#include "cobia.h"
#include "virt.h"
#include "xml.h"
#include "console.h"

#define ESC         0x1b
#define TOPBAR_H    5
#define SIDEBAR_W   30

enum selected {
    DOMS,
    NETS,
    SHELL
};

int HEIGHT                  = 0;
int WIDTH                   = 0;
int DOMLIST_H               = 0;
void *WIN                   = NULL;
void *MAIN_WIN              = NULL;
void *SIDE_WIN              = NULL;

int SELECTED                = DOMS;
int HIGHLIGHT               = 0;
int CHOICE                  = 0;

keyval_t settings[MAXSET]   = {0};

int TOTAL_VM_COUNT          = 0;
int TOTAL_NET_COUNT         = 0;
int TOTAL_KEY_COUNT         = 0;

char *DOMAIN_NAMES[MAXVMS]  = {0};

typedef struct {
    virStreamPtr stream;
    VTerm *vt;
    VTermScreen *vtscr;
    VTermState *vstate;
    int rows, cols;
    pthread_mutex_t m;
    volatile int done, closed, error;
} console_ctx;

void vterm_output(const char *s, size_t len, void *user)
{
    console_ctx *ctx = user;
    while (len > 0) {
        int sent = virStreamSend(ctx->stream, s, len);
        if (sent <= 0) break;

        s += sent;
        len -= sent;
    }
}

void set_title(void)
{
    char *title;
    switch (SELECTED) {
    case DOMS:
        title = " Domain ";
        break;
    case NETS:
        title = " Network ";
        break;
    case SHELL:
        title = " Shell ";
        break;
    default:
        break;
    }

    mvwaddstr(MAIN_WIN, 0, (WIDTH - SIDEBAR_W)/2 - strlen(title)/2, title);
}

void tconsole_render(console_ctx *ctx)
{
    curs_set(1);
    for (int row = 2; row < ctx->rows; ++row) {
        wmove(MAIN_WIN, row, 1);
        for (int col = 0; col < ctx->cols; ++col) {
            VTermScreenCell cell;
            if (!vterm_screen_get_cell(ctx->vtscr,
                        (VTermPos){ .row = row-2, .col = col }, &cell))
                continue;

            chtype a = A_NORMAL;
            if (cell.attrs.bold)        a |= A_BOLD;
            if (cell.attrs.underline)   a |= A_UNDERLINE;
            if (cell.attrs.reverse)     a |= A_REVERSE;
            if (cell.attrs.blink)       a |= A_BLINK;
            if (cell.attrs.italic)      a |= A_ITALIC;

            uint32_t ch = cell.chars[0];
            if (ch == 0 || ch == (uint32_t)-1)
                ch = ' ';

            if (ch < 128) {
                wattron(MAIN_WIN, a);
                waddch(MAIN_WIN, ch);
                wattroff(MAIN_WIN, a);
            } else {
                wchar_t wcs[2] = { (wchar_t)ch, 0 };
                cchar_t cc;
                setcchar(&cc, wcs, a, 0, NULL);
                wadd_wch(MAIN_WIN, &cc);
            }
        }
    }

    mvwhline(MAIN_WIN, 0, 1, ACS_HLINE, WIDTH - SIDEBAR_W - 2);
    mvwhline(MAIN_WIN, HEIGHT - TOPBAR_H - 1, 1, ACS_HLINE, WIDTH - SIDEBAR_W - 2);
    set_title();

    VTermPos cp;
    vterm_state_get_cursorpos(ctx->vstate, &cp);
    wmove(MAIN_WIN, cp.row+1, cp.col+1);
    wrefresh(MAIN_WIN);
}

void *tconsole_reader(void *arg)
{
    console_ctx *ctx = arg;
    char buf[CONBUF_SIZE];

    for (;;) {
        int r = virStreamRecv(ctx->stream, buf, sizeof(buf));
        if (r == 0) {
            ctx->closed = 1;
            break;
        }

        if (r < 0) {
            ctx->error = 1;
            break;
        }

        pthread_mutex_lock(&ctx->m);
        vterm_input_write(ctx->vt, buf, (size_t)r);
        tconsole_render(ctx);
        pthread_mutex_unlock(&ctx->m);
    }

    ctx->done = 1;
    return NULL;
}

int start_tconsole(virConnectPtr conn, const char *name)
{
    int rc = 0;
    pthread_t td;
    virDomainPtr dom;
    virStreamPtr stream;

    dom = get_domain(conn, name);
    if (!dom) return 1;

    stream = virStreamNew(conn, 0);
    if (!stream) {
        virDomainFree(dom);
        return 1;
    }

    if (virDomainOpenConsole(dom, NULL, stream, 0) < 0) {
        virStreamFree(stream);
        virDomainFree(dom);
        return 1;
    }

    console_ctx ctx = {
        .stream = stream,
        .m = PTHREAD_MUTEX_INITIALIZER,
        .done = 0, .closed = 0, .error = 0
    };

    getmaxyx(MAIN_WIN, ctx.rows, ctx.cols);
    ctx.vt = vterm_new(ctx.rows-2, ctx.cols);
    vterm_set_utf8(ctx.vt, 1);
    ctx.vtscr = vterm_obtain_screen(ctx.vt);
    ctx.vstate = vterm_obtain_state(ctx.vt);
    vterm_screen_reset(ctx.vtscr, 1);
    vterm_output_set_callback(ctx.vt, vterm_output, &ctx);

    nodelay(MAIN_WIN, 1);
    scrollok(MAIN_WIN, 1);
    pthread_create(&td, NULL, tconsole_reader, &ctx);

    while (!ctx.done) {
        pthread_mutex_lock(&ctx.m);
        int c = wgetch(MAIN_WIN);
        pthread_mutex_unlock(&ctx.m);

        if (c == ERR) { napms(10); continue; }
        if (c == ESC) break;
        if (c == '\n') c = '\r';

        if (!ctx.closed) {
            char ch = (char)c;
            if (virStreamSend(stream, &ch, 1) < 0) {
                rc = -1;
                break;
            }
        }
    }

    if (!ctx.closed)
        virStreamAbort(ctx.stream);
    pthread_join(td, NULL);
    virStreamFree(stream);
    virDomainFree(dom);
    curs_set(0);
    return rc;
}

void get_domain_name_list(virConnectPtr conn)
{
    virDomainPtr *doms = get_all_domains(conn);
    if (doms == NULL) return;

    size_t count = 0;
    for (int i = 0; i < TOTAL_VM_COUNT; ++i) {
        if (!doms[i]) continue;

        const char *name = virDomainGetName(doms[i]);
        if (name) DOMAIN_NAMES[count++] = (char *)name;
    }
}

void dom_list(virConnectPtr conn)
{
    virDomainPtr *doms = get_all_domains(conn);
    if (doms == NULL) return;

    for (int i = 0; i < TOTAL_VM_COUNT; ++i) {
        DOMLIST_H = i;
        if (!doms[i]) return;

        const char *name = virDomainGetName(doms[i]);
        int id = virDomainGetID(doms[i]);

        char id_str[32];
        snprintf(id_str, 32, " %d", id);
        if (HIGHLIGHT == i && SELECTED == DOMS) {
            init_pair(5, 0, 7);
            wcolor_set(SIDE_WIN, 5, NULL);
        } else {
            init_pair(4, 7, 0);
            wcolor_set(SIDE_WIN, 4, NULL);
        }

        int id_pad = id > -1 ? strlen(id_str) + 1 : 0;
        int rpad_size = SIDEBAR_W - strlen(name) - 5 - id_pad;
        char rpad[rpad_size];
        snprintf(rpad, rpad_size, "%*s", rpad_size, " ");
        mvwprintw(SIDE_WIN, i + 1, 0, " %2s - %s%s", id == -1 ? " *" : id_str, name, rpad);
        virDomainFree(doms[i]);
    }
}

void net_list(virConnectPtr conn)
{
    virNetworkPtr *nets = get_all_networks(conn);
    if (nets == NULL) return;

    int start = DOMLIST_H + 4;
    for (int i = 0; i < TOTAL_NET_COUNT; ++i) {
        if (nets[i]) {
            const char *name = virNetworkGetName(nets[i]);
            int vpos = start + i;

            int rpad_size = SIDEBAR_W - strlen(name) - 4;
            char rpad[rpad_size];
            snprintf(rpad, rpad_size, "%*s", rpad_size, " ");
            if (HIGHLIGHT == i && SELECTED == NETS) {
                init_pair(5, 0, 7);
                wcolor_set(SIDE_WIN, 5, NULL);
                mvwprintw(SIDE_WIN, vpos, 0, "  * - %s%s", name, rpad);
            } else {
                init_pair(4, 7, 0);
                wcolor_set(SIDE_WIN, 4, NULL);
                mvwprintw(SIDE_WIN, vpos, 0, "  * - %s%s", name, rpad);
            }
        }
    }
}

void show_info(virConnectPtr conn, const char *name)
{
    virDomainPtr dom = get_domain(conn, name);
    if (dom != NULL) {
        virDomainInfo dm;
        if (virDomainGetInfo(dom, &dm) == 0) {
            mvwprintw(MAIN_WIN, 1, 2, "State: %s", dm.state == 1 ? "Running" : "Stopped");
            mvwprintw(MAIN_WIN, 2, 2, "Max Memory: %lu", dm.maxMem);
            mvwprintw(MAIN_WIN, 3, 2, "CPU nr: %d", dm.nrVirtCpu);
        }

        if (dm.state == 1) {
            virDomainInterfacePtr *ifaces = NULL;
            int nc = virDomainInterfaceAddresses(dom, &ifaces, VIR_DOMAIN_INTERFACE_ADDRESSES_SRC_LEASE, 0);
            for (int i = 0; i < nc; ++i) {
                for (size_t j = 0; j < ifaces[i]->naddrs; ++j) {
                    mvwprintw(MAIN_WIN, 4 + i, 2, "IP Addresses: %s", ifaces[i]->addrs[j].addr);
                }
            }
        }

        virDomainFree(dom);
    }
}

void show_ninfo(virConnectPtr conn, const char *name)
{
    char *netxml = get_network_settings(conn, name);
    if (netxml != NULL) {
        xmlDocPtr doc = xmlReadMemory(netxml, strlen(netxml), "n.xml", NULL, XML_PARSE_RECOVER | XML_PARSE_NOBLANKS);
        if (doc == NULL) {
            fprintf(stderr, "Failed to parse network xml\n");
            return;
        }

        mvwprintw(MAIN_WIN, 1, 2, "Name: %s", xpath_get(doc, "/network/name"));
        mvwprintw(MAIN_WIN, 2, 2, "UUID: %s", xpath_get(doc, "/network/uuid"));
        mvwprintw(MAIN_WIN, 3, 2, "Bridge Name: %s", xpath_get(doc, "/network/bridge/@name"));
        mvwprintw(MAIN_WIN, 4, 2, "Mode: %s", xpath_get(doc, "/network/forward/@mode"));
        mvwprintw(MAIN_WIN, 5, 2, "IP: %s", xpath_get(doc, "/network/ip/@address"));
        mvwprintw(MAIN_WIN, 6, 2, "DCHP Range: %s - %s", xpath_get(doc, "/network/ip/dhcp/range/@start"),
                xpath_get(doc, "/network/ip/dhcp/range/@end"));
    }

    virNetworkPtr net = get_network(conn, name);
    if (net != NULL) {
        int state = virNetworkIsActive(net);
        if (state) {
            mvwprintw(MAIN_WIN, 7, 2, "State: Active");
        } else {
            mvwprintw(MAIN_WIN, 7, 2, "State: Inactive");
        }
    }

    return;
}

int main(int argc, char **argv)
{
    virConnectPtr conn;
    conn = virConnectOpen("qemu:///system");
    if (conn == NULL) {
        fprintf(stderr, "Failed to connect to 'qemu:///system'.\n");
        return 1;
    }

    setlocale(LC_ALL, "");
    WIN = initscr();
    cbreak();
    noecho();
    nodelay(WIN, 1);
    curs_set(0);
    start_color();
    use_default_colors();
    init_pair(1, 15, 235);
    wbkgd(WIN, COLOR_PAIR(1));

    WIDTH = getmaxx(WIN);
    HEIGHT = getmaxy(WIN);

    char *title = "cobia v0.2.0";
    mvwaddstr(WIN, HEIGHT - 1, WIDTH - (int)strlen(title) - 1, title);

    init_pair(2, 7, 8);
    MAIN_WIN = newwin(HEIGHT - TOPBAR_H, WIDTH - SIDEBAR_W, 0, SIDEBAR_W);
    nodelay(MAIN_WIN, 1);
    mvwhline(MAIN_WIN, 0, 1, ACS_HLINE, WIDTH - SIDEBAR_W - 2);
    mvwhline(MAIN_WIN, HEIGHT - TOPBAR_H - 1, 1, ACS_HLINE, WIDTH - SIDEBAR_W - 2);
    wbkgd(MAIN_WIN, COLOR_PAIR(2));

    init_pair(3, 15, 0);
    SIDE_WIN = newwin(HEIGHT - TOPBAR_H, SIDEBAR_W, 0, 0);
    nodelay(SIDE_WIN, 1);
    wbkgd(SIDE_WIN, COLOR_PAIR(3));

    wattron(SIDE_WIN, A_BOLD);
    char *dom_title = "Domains";
    mvwaddstr(SIDE_WIN, 0, 1 , dom_title);
    wattroff(SIDE_WIN, A_BOLD);
    dom_list(conn);

    wattron(SIDE_WIN, A_BOLD);
    char *net_title = "Networks";
    mvwaddstr(SIDE_WIN, DOMLIST_H + 3, 1, net_title);
    wattroff(SIDE_WIN, A_BOLD);
    net_list(conn);

    set_title();
    wrefresh(WIN);
    wrefresh(MAIN_WIN);
    wrefresh(SIDE_WIN);

    int running = 1;
    while(running) {
        char ch = wgetch(WIN);
        switch (ch) {
        case 'g':
            HIGHLIGHT = 0;
            break;
        case 'G':
            HIGHLIGHT = DOMLIST_H;
            break;
        case 'j':
            HIGHLIGHT += 1;
            break;
        case 'k':
            HIGHLIGHT -= 1;
            break;
        case 'q':
            running = 0;
            break;
        case 's':
            SELECTED = SHELL;
            get_domain_name_list(conn);
            start_tconsole(conn, DOMAIN_NAMES[HIGHLIGHT]);
            SELECTED = DOMS;
            break;
        case 'S':
            get_domain_name_list(conn);
            start_domain(conn, DOMAIN_NAMES[HIGHLIGHT]);
            break;
        case 'H':
            get_domain_name_list(conn);
            stop_domain(conn, DOMAIN_NAMES[HIGHLIGHT]);
            break;
        case '\t':
            if (SELECTED == DOMS) {
                SELECTED = NETS;
                HIGHLIGHT = 0;
            } else {
                SELECTED = DOMS;
                HIGHLIGHT = 0;
            }
            break;
        default:
            break;
        }

        if (ch == 10) CHOICE = HIGHLIGHT+1;
        if (ch == 10 && CHOICE == HIGHLIGHT+1) {
            wclear(MAIN_WIN);
            mvwhline(MAIN_WIN, 0, 1, ACS_HLINE, WIDTH - SIDEBAR_W - 2);
            mvwhline(MAIN_WIN, HEIGHT - TOPBAR_H - 1, 1, ACS_HLINE, WIDTH - SIDEBAR_W - 2);
            set_title();

            virDomainPtr dom = NULL;
            virDomainPtr *doms = NULL;
            virNetworkPtr *nets = NULL;
            switch (SELECTED) {
            case DOMS:
                doms = get_all_domains(conn);
                if (doms == NULL) return 1;
                for (size_t i = 0; i < TOTAL_VM_COUNT; ++i) {
                    if (!doms[i]) break;
                    if ((int)i + 1 == CHOICE) {
                        show_info(conn, virDomainGetName(doms[i]));
                        break;
                    }
                }
                break;
            case NETS:
                nets = get_all_networks(conn);
                if (nets == NULL) return 1;
                for (size_t i = 0; i < TOTAL_VM_COUNT; ++i) {
                    if (!nets[i]) break;
                    if ((int)i + 1 == CHOICE) {
                        show_ninfo(conn, virNetworkGetName(nets[i]));
                        break;
                    }
                }
                break;
            default:
                break;
            }
        }

        dom_list(conn);
        net_list(conn);

        wrefresh(WIN);
        wrefresh(MAIN_WIN);
        wrefresh(SIDE_WIN);
        usleep(1000 * 16);
    }

    nocbreak();
    endwin();
    virConnectClose(conn);
    return 0;
}
