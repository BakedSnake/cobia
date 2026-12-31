#include <ncursesw/ncurses.h>
#include <libvirt/libvirt.h>
#include <vterm.h>
#include <wchar.h>

#define ESC         0x1b
#define TOPBAR_H    5
#define SIDEBAR_W   30

enum selected {
    DOMS,
    NETS,
    SHELL
};

typedef struct {
    virStreamPtr stream;
    VTerm *vt;
    VTermScreen *vtscr;
    VTermState *vstate;
    int rows, cols;
    pthread_mutex_t m;
    volatile int done, closed, error;
} console_ctx;

void get_domain_name_list(virConnectPtr conn);

void render_domain_list(virConnectPtr conn);

void render_net_list(virConnectPtr conn);

void render_main_win_title(void);

void render_domain_info(virConnectPtr conn, const char *name);

void render_net_info(virConnectPtr conn, const char *name);

void vterm_output(const char *s, size_t len, void *user);

void render_tconsole(console_ctx *ctx);

void *tconsole_reader(void *arg);

int start_tconsole(virConnectPtr conn, const char *name);
