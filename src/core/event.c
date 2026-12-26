/* Event model helpers + library lifecycle — see include/oriel/event.h
 * and include/oriel/oriel.h.
 *
 * The oriel_event struct itself is pure data (backends fill it and pass
 * it to oriel_session_dispatch); what lives here is library-wide
 * init/teardown and the small event-introspection helpers examples use.
 */
#include "oriel/oriel.h"

#include <string.h>

/* ---- event helpers ---------------------------------------------------------- */

const char *oriel_event_type_name(oriel_event_type t)
{
    switch (t) {
    case ORIEL_EV_KEY:             return "key";
    case ORIEL_EV_POINTER_BUTTON:  return "pointer-button";
    case ORIEL_EV_POINTER_MOTION:  return "pointer-motion";
    case ORIEL_EV_SURFACE_MAP:     return "surface-map";
    case ORIEL_EV_SURFACE_UNMAP:   return "surface-unmap";
    case ORIEL_EV_SURFACE_DESTROY: return "surface-destroy";
    case ORIEL_EV_SURFACE_GEOM:    return "surface-geometry";
    case ORIEL_EV_SURFACE_TITLE:   return "surface-title";
    case ORIEL_EV_SURFACE_APPID:   return "surface-appid";
    case ORIEL_EV_SURFACE_STATE:   return "surface-state";
    case ORIEL_EV_FOCUS_IN:        return "focus-in";
    case ORIEL_EV_FOCUS_OUT:       return "focus-out";
    case ORIEL_EV_OUTPUT_ADD:      return "output-add";
    case ORIEL_EV_OUTPUT_REMOVE:   return "output-remove";
    case ORIEL_EV_OUTPUT_MODE:     return "output-mode";
    case ORIEL_EV_SCREENSAVER:     return "screensaver";
    case ORIEL_EV_SESSION:         return "session";
    case ORIEL_EV_TRAY_ADD:        return "tray-add";
    case ORIEL_EV_TRAY_REMOVE:     return "tray-remove";
    case ORIEL_EV_TRAY_UPDATE:     return "tray-update";
    case ORIEL_EV_NOTIFY_ADD:      return "notify-add";
    case ORIEL_EV_NOTIFY_UPDATE:   return "notify-update";
    case ORIEL_EV_NOTIFY_REMOVE:   return "notify-remove";
    case ORIEL_EV_DND_ENTER:       return "dnd-enter";
    case ORIEL_EV_DND_POSITION:    return "dnd-position";
    case ORIEL_EV_DND_LEAVE:       return "dnd-leave";
    case ORIEL_EV_DND_DROP:        return "dnd-drop";
    case ORIEL_EV_DND_DATA:        return "dnd-data";
    case ORIEL_EV_DND_STATUS:      return "dnd-status";
    case ORIEL_EV_DND_FINISHED:    return "dnd-finished";
    case ORIEL_EV_SURFACE_WORKSPACE: return "surface.workspace";
    case ORIEL_EV_SURFACE_OUTPUT:    return "surface.output";
    case ORIEL_EV_OUTPUT_WORKSPACE:  return "output.workspace";
    case ORIEL_EV_SURFACE_REQUEST:  return "surface-request";
    case ORIEL_EV_SESSION_REQUEST:  return "session-request";
    case ORIEL_EV_WM_REPLACED:      return "wm-replaced";
    case ORIEL_EV_USER:            return "user";
    }
    return "unknown";
}

/* ---- library lifecycle -------------------------------------------------------- */

static int g_init_count = 0;

int oriel_init(void)
{
    /* Re-entrant: an app (or several examples in one process, as the
     * unit tests do) may init/fini repeatedly; only the outermost pair
     * touches global state. */
    if (g_init_count++ > 0)
        return 0;

    /* Colors on by default when stderr is a real terminal. */
    oriel_log_set_colors(isatty(2) != 0);

    const char *lvl = getenv("ORIEL_LOG_LEVEL");
    if (lvl && *lvl) {
        if      (strcmp(lvl, "trace") == 0) oriel_log_set_level(ORIEL_LOG_TRACE);
        else if (strcmp(lvl, "debug") == 0) oriel_log_set_level(ORIEL_LOG_DEBUG);
        else if (strcmp(lvl, "info")  == 0) oriel_log_set_level(ORIEL_LOG_INFO);
        else if (strcmp(lvl, "warn")  == 0) oriel_log_set_level(ORIEL_LOG_WARN);
        else if (strcmp(lvl, "error") == 0) oriel_log_set_level(ORIEL_LOG_ERROR);
    }
    return 0;
}

void oriel_fini(void)
{
    if (g_init_count == 0)
        return;   /* fini without init: be a no-op, not a crash */
    if (--g_init_count > 0)
        return;
    /* Nothing else holds global state today; the logger falls back to
     * defaults so a fini/init cycle behaves like a fresh library. */
    oriel_log_set_colors(false);
}
