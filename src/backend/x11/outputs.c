/* Output detection: RandR 1.2+ (runtime) -> Xinerama -> single screen. */
#include "x11_int.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "oriel/log.h"
#include "oriel/util.h"

void oriel_x11_detect_outputs(oriel_x11 *x)
{
    if (!x || !x->session) return;

    /* Start fresh (hotplug rebuilds the list). */
    oriel_list_link *p, *tmp;
    oriel_list_foreach_safe(&x->session->outputs, p, tmp) {
        oriel_output *o = oriel_list_entry(p, oriel_output, link);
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
        info.id = 1;
        info.primary = true;
        oriel_session_add_output(x->session, &info);
    }

    oriel_info("x11: %zu output(s) detected", oriel_session_output_count(x->session));
}

bool oriel_x11_query_outputs(oriel_x11 *x)
{
    if (!x) return false;
    oriel_x11_detect_outputs(x);
    return oriel_session_output_count(x ? x->session : NULL) > 0;
}
