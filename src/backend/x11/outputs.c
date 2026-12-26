/* Output detection: RandR 1.2+ (runtime) -> Xinerama -> single screen. */
#include "x11_int.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "oriel/log.h"
#include "oriel/util.h"

/* One line per output at info level: the e2e suite (and any human)
 * reads what the compositor actually believes the screen is -- on
 * some Xvfb builds the RandR CRTC disagrees with the root window. */
static void log_output(const oriel_output_info *info)
{
    oriel_info("x11: output '%s' %ux%u+%u+%u%s", info->name,
               info->width, info->height, info->x, info->y,
               info->primary ? " primary" : "");
}

/* Snapshot of the output set before a rebuild, for diffing. */
typedef struct out_snap {
    uint32_t id;
    int32_t x, y, w, h;
} out_snap;

/* Detect outputs, diffing against the previous set so the WM receives
 * ORIEL_EV_OUTPUT_ADD / _REMOVE / _MODE events on hotplug. */
__attribute__((visibility("hidden"))) void oriel_x11_detect_outputs(oriel_x11 *x)
{
    if (!x || !x->session) return;

    /* Fixed-limit removal: the rebuild used to cap the snapshot (and
     * the visible-workspace memory) at 16 outputs and silently drop
     * the rest.  Count first, allocate exactly. */
    size_t nold = 0;
    oriel_list_link *p;
    oriel_list_foreach(&x->session->outputs, p)
        nold++;
    out_snap *old = nold ? oriel_xcalloc(nold, sizeof(*old)) : NULL;
    size_t ifill = 0;
    if (old) {   /* -fanalyzer: prove old non-NULL before the writes
                  * (xcalloc aborts on OOM; the guard documents it) */
        oriel_list_foreach(&x->session->outputs, p) {
            oriel_output *o = oriel_list_entry(p, oriel_output, link);
            if (ifill >= nold) break;   /* count moved under us */
            old[ifill].id = o->info.id;
            old[ifill].x = o->info.x;
            old[ifill].y = o->info.y;
            old[ifill].w = o->info.width;
            old[ifill].h = o->info.height;
            ifill++;
            /* Preserve visible workspace per output id where possible. */
        }
    }

    /* Visible-workspace memory across the rebuild: keep per output id. */
    struct { uint32_t id; int ws; } *keep_ws =
        nold ? oriel_xcalloc(nold, sizeof(*keep_ws)) : NULL;
    size_t nkeep = 0;
    if (keep_ws) {   /* same -fanalyzer proof as 'old' above */
        oriel_list_foreach(&x->session->outputs, p) {
            oriel_output *o = oriel_list_entry(p, oriel_output, link);
            if (nkeep >= nold) break;
            keep_ws[nkeep].id = o->info.id;
            keep_ws[nkeep].ws = o->visible_ws;
            nkeep++;
        }
    }

    /* Start fresh (hotplug rebuilds the list). */
    oriel_list_link *p2, *tmp;
    oriel_list_foreach_safe(&x->session->outputs, p2, tmp) {
        oriel_output *o = oriel_list_entry(p2, oriel_output, link);
        oriel_session_remove_output(x->session, o);
    }

    bool found = false;

    /* --- RandR 1.2+ monitors via CRTC geometry ---------------------------- */
    if (g_oriel_dyn.XRRGetScreenResources && g_oriel_dyn.XRRGetCrtcInfo &&
        g_oriel_dyn.XRRGetOutputInfo) {
        XRRScreenResources *res = g_oriel_dyn.XRRGetScreenResources(x->dpy, x->root);
        if (res) {
            RROutput primary = g_oriel_dyn.XRRGetOutputPrimary
                ? g_oriel_dyn.XRRGetOutputPrimary(x->dpy, x->root) : None;
            bool first_connected = true;   /* fallback primary when RandR
                                            * reports none (e.g. Xvfb) */
            for (int i = 0; i < res->noutput; i++) {
                XRROutputInfo *out = g_oriel_dyn.XRRGetOutputInfo(x->dpy, res,
                                                                  res->outputs[i]);
                if (!out) continue;
                if (out->connection == RR_Connected && out->crtc) {
                    XRRCrtcInfo *crtc = g_oriel_dyn.XRRGetCrtcInfo(x->dpy, res,
                                                                  out->crtc);
                    if (crtc && crtc->width > 0) {
                        oriel_output_info info;
                        memset(&info, 0, sizeof(info));
                        snprintf(info.name, sizeof(info.name), "%.*s",
                                 out->nameLen, out->name ? out->name : "?");
                        info.x = crtc->x;
                        info.y = crtc->y;
                        info.width = (int32_t)crtc->width;
                        info.height = (int32_t)crtc->height;
                        info.mm_width = (int32_t)out->mm_width;
                        info.mm_height = (int32_t)out->mm_height;
                        info.id = (uint32_t)res->outputs[i];
                        info.primary = (res->outputs[i] == primary) ||
                                       (primary == None && first_connected);
                        log_output(&info);
                        oriel_session_add_output(x->session, &info);
                        first_connected = false;
                        found = true;
                    }
                    if (crtc) g_oriel_dyn.XRRFreeCrtcInfo(crtc);
                }
                g_oriel_dyn.XRRFreeOutputInfo(out);
            }
            g_oriel_dyn.XRRFreeScreenResources(res);
        }
    }

    /* --- Xinerama fallback --------------------------------------------------- */
    if (!found && g_oriel_dyn.XineramaQueryScreens && g_oriel_dyn.XineramaIsActive(x->dpy)) {
        int n = 0;
        XineramaScreenInfo *si = g_oriel_dyn.XineramaQueryScreens(x->dpy, &n);
        if (si) {
            for (int i = 0; i < n; i++) {
                oriel_output_info info;
                memset(&info, 0, sizeof(info));
                snprintf(info.name, sizeof(info.name), "xinerama-%d", i);
                info.x = si[i].x_org;
                info.y = si[i].y_org;
                info.width = (int32_t)si[i].width;
                info.height = (int32_t)si[i].height;
                /* Xinerama exposes no physical size; leave mm at 0. */
                info.id = (uint32_t)(1000 + i);
                info.primary = (i == 0);
                log_output(&info);
                oriel_session_add_output(x->session, &info);
                found = true;
            }
            XFree(si);
        }
    }

    /* --- Last resort: the whole screen ------------------------------------- */
    if (!found) {
        oriel_output_info info;
        memset(&info, 0, sizeof(info));
        snprintf(info.name, sizeof(info.name), "screen-%d", x->screen);
        info.x = 0;
        info.y = 0;
        info.width = DisplayWidth(x->dpy, x->screen);
        info.height = DisplayHeight(x->dpy, x->screen);
        info.mm_width = DisplayWidthMM(x->dpy, x->screen);
        info.mm_height = DisplayHeightMM(x->dpy, x->screen);
        log_output(&info);
        info.id = 1;
        info.primary = true;
        oriel_session_add_output(x->session, &info);
    }

    /* Restore per-output visible workspace memory. */
    oriel_list_foreach(&x->session->outputs, p) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        for (size_t i = 0; i < nkeep; i++) {
            if (keep_ws[i].id == o->info.id) {
                o->visible_ws = keep_ws[i].ws;
                break;
            }
        }
    }

    /* Diff against the snapshot: emit add/remove/mode events. */
    bool changed = nold != oriel_session_output_count(x->session);
    oriel_list_foreach(&x->session->outputs, p) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
        bool existed = false;
        for (size_t i = 0; i < nold; i++) {
            if (old[i].id == o->info.id) {
                existed = true;
                if (old[i].w != o->info.width || old[i].h != o->info.height ||
                    old[i].x != o->info.x || old[i].y != o->info.y) {
                    oriel_event e = {
                        .type = ORIEL_EV_OUTPUT_MODE,
                        .output = o->info.id,
                    };
                    oriel_session_dispatch(x->session, &e);
                }
                break;
            }
        }
        if (!existed) {
            oriel_event e = {
                .type = ORIEL_EV_OUTPUT_ADD,
                .output = o->info.id,
            };
            oriel_session_dispatch(x->session, &e);
            changed = true;
        }
    }
    for (size_t i = 0; i < nold; i++) {
        bool still = false;
        oriel_list_foreach(&x->session->outputs, p) {
            oriel_output *o = oriel_list_entry(p, oriel_output, link);
            if (o->info.id == old[i].id) { still = true; break; }
        }
        if (!still) {
            oriel_event e = {
                .type = ORIEL_EV_OUTPUT_REMOVE,
                .output = old[i].id,
            };
            oriel_session_dispatch(x->session, &e);
            changed = true;
        }
    }

    oriel_info("x11: %zu output(s) detected", oriel_session_output_count(x->session));
    ORIEL_UNUSED(changed);
    free(old);
    free(keep_ws);
}

/* RandR event handling: RRScreenChangeNotify and output change events.
 * Called from x11.c for events on the RandR event base. */
__attribute__((visibility("hidden"))) void oriel_x11_handle_randr_events(oriel_x11 *x, XEvent *ev)
{
    if (!x || !ev || !x->session) return;
    if (!x->caps.randr) return;
    /* The generic-event plumbing for RRScreenChangeNotify (XGE) is
     * verbose; the reliable approach: any RandR event triggers a
     * re-detection with diffing — cheap (a few RandR round-trips) and
     * idempotent.  The WM receives normalized OUTPUT_* events. */
    oriel_x11_detect_outputs(x);
    /* Re-arrange windows on the new geometry (policy default).  The WM
     * may install its own handler and consume OUTPUT_* first. */
    oriel_session_arrange(x->session);
}

/* Subscribe to RandR notifications so hotplug turns into events. */
__attribute__((visibility("hidden"))) void oriel_x11_watch_randr(oriel_x11 *x)
{
    if (!x || !x->caps.randr) return;
    if (g_oriel_dyn.XRRSelectInput) {
        g_oriel_dyn.XRRSelectInput(x->dpy, x->root,
                                   RRScreenChangeNotifyMask |
                                   RRCrtcChangeNotifyMask |
                                   RROutputChangeNotifyMask);
        oriel_debug("x11: RandR notifications armed");
    }
}

bool oriel_x11_query_outputs(oriel_x11 *x)
{
    if (!x) return false;
    oriel_x11_detect_outputs(x);
    return oriel_session_output_count(x ? x->session : NULL) > 0;
}
