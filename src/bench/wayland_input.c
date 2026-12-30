// Standalone regression harness. A local socketpair exercises libwayland's
// actual read/dispatch protocol without opening a window or grabbing input.
#include "../client/wl_presenter.c"
#include <assert.h>

static void done(void *data, struct wl_callback *cb, uint32_t serial) {
    *(uint32_t *)data = serial;
    wl_callback_destroy(cb);
}

int main(void) {
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    QrWlPresenter p = {0};
    p.display = wl_display_connect_to_fd(fd[0]);
    assert(p.display);
    bool writable;
    for (int i = 0; i < 10; ++i) {
        assert(qr_wl_prepare_poll(&p, &writable) == 0 && !writable);
        assert(qr_wl_dispatch_pending(&p, false));
    }
    const struct wl_callback_listener listener = { .done = done };
    uint32_t serial = 0;
    for (uint32_t i = 1; i <= 2; ++i) {
        struct wl_callback *cb = wl_display_sync(p.display);
        wl_callback_add_listener(cb, &listener, &serial);
        assert(qr_wl_prepare_poll(&p, &writable) == 0 && !writable);
        uint32_t req[3];
        assert(recv(fd[1], req, sizeof(req), MSG_WAITALL) == sizeof(req));
        const uint32_t reply[] = { req[2], 12u << 16, i };
        assert(write(fd[1], reply, sizeof(reply)) == sizeof(reply));
        if (i == 1) {
            assert(qr_wl_dispatch_pending(&p, true));
        } else {
            // Events already queued in libwayland must wake the outer loop.
            assert(wl_display_read_events(p.display) == 0);
            assert(qr_wl_prepare_poll(&p, &writable) == 1);
            assert(qr_wl_dispatch_pending(&p, false));
        }
        assert(serial == i);
    }
    wl_display_disconnect(p.display);
    close(fd[1]);

    p.lock_active = true;
    for (int i = 0; i < 4096; ++i)
        on_rel_ptr_motion(&p, NULL, 0, 0, 0, 0, 64, -128);
    push_ev(&p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_BUTTON });
    push_ev(&p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_REL, .x = 7 });
    QrWlEvent ev;
    assert(qr_wl_pop_event(&p, &ev) && ev.x == 1024 && ev.y == -2048);
    assert(qr_wl_pop_event(&p, &ev) && ev.type == QR_WL_EV_MOUSE_BUTTON);
    assert(qr_wl_pop_event(&p, &ev) && ev.x == 7);
    assert(!qr_wl_pop_event(&p, &ev));
    puts("Wayland read, cancel, queued callback and motion checks passed");
}
