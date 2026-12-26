/* Unified input/compositor event model — backend-neutral.
 *
 * X11 and Wayland events are normalized into these structs before they
 * reach WM logic, so layout/focus code is written exactly once.
 */
#ifndef ORIEL_EVENT_H
#define ORIEL_EVENT_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Surface/window types used across Oriel. */
typedef enum {
    ORIEL_SURFACE_X11    = 0,  /* X11 managed window (via the X11 backend) */
    ORIEL_SURFACE_WAYLAND,     /* wl_surface from a nested Wayland client  */
    ORIEL_SURFACE_INTERNAL,     /* bar, overlay, popup drawn by Oriel itself */
} oriel_surface_kind;

/* A backend-neutral "window handle".  X11: the XID window; the backend
 * keeps the metadata.  Wayland: surface id in the session table. */
typedef uint64_t oriel_surface_id;

/* Mouse buttons, normalized (X button numbering == Linux/Wayland). */
enum {
    ORIEL_BTN_LEFT    = 0x110,
    ORIEL_BTN_RIGHT   = 0x111,
    ORIEL_BTN_MIDDLE  = 0x112,
    ORIEL_BTN_SCROLL_UP    = 0x115,
    ORIEL_BTN_SCROLL_DOWN  = 0x116,
    ORIEL_BTN_SCROLL_LEFT  = 0x114,
    ORIEL_BTN_SCROLL_RIGHT = 0x113,
    ORIEL_BTN_EXTRA   = 0x117,  /* buttons 8/9: back/forward */
    ORIEL_BTN_SIDE    = 0x118,
};

/* Key modifiers (matches Linux input codes, X11 masks are translated). */
enum {
    ORIEL_MOD_SHIFT = 1 << 0,
    ORIEL_MOD_CTRL  = 1 << 1,
    ORIEL_MOD_ALT   = 1 << 2,   /* Mod1  */
    ORIEL_MOD_LOGO  = 1 << 3,   /* Mod4  */
    ORIEL_MOD_MOD2  = 1 << 4,
    ORIEL_MOD_MOD3  = 1 << 5,
    ORIEL_MOD_MOD5  = 1 << 6,
};

/* Keyboard event, keymap-agnostic (raw keycodes + translated state). */
typedef struct oriel_key_event {
    uint32_t keycode;   /* backend keycode (X11: keysym-agnostic raw; evdev on wl) */
    uint32_t keysym;    /* normalized keysym (X11: XKeysymToKeysym result) */
    uint32_t mods;      /* ORIEL_MOD_* before this event */
    uint32_t mods_after;/* ORIEL_MOD_* after this event */
    bool     down;      /* true = press, false = release */
} oriel_key_event;

/* Pointer event. */
typedef struct oriel_pointer_event {
    int32_t  x, y;          /* root/absolute coordinates */
    int32_t  dx, dy;        /* relative motion (raw where available) */
    uint32_t button;        /* ORIEL_BTN_* (button events) */
    uint32_t mods;          /* current modifiers */
    bool     down;          /* press/release for button events */
} oriel_pointer_event;

/* What a pointer motion is crossing. */
typedef enum {
    ORIEL_POINTER_MOTION_ABSOLUTE = 0,
    ORIEL_POINTER_MOTION_RELATIVE,
} oriel_pointer_motion_kind;

/* Drag-and-drop actions (normalized from XdndAction* atoms). */
typedef enum {
    ORIEL_DND_ACTION_NONE = 0,   /* refusal / no action negotiated */
    ORIEL_DND_ACTION_COPY,       /* XdndActionCopy (the default)      */
    ORIEL_DND_ACTION_MOVE,       /* XdndActionMove                    */
    ORIEL_DND_ACTION_LINK,       /* XdndActionLink                    */
    ORIEL_DND_ACTION_ASK,        /* XdndActionAsk                     */
    ORIEL_DND_ACTION_PRIVATE,    /* XdndActionPrivate                 */
} oriel_dnd_action;

/* Window management event, normalized. */
typedef enum {
    ORIEL_EV_KEY             = 1,   /* keyboard press/release          */
    ORIEL_EV_POINTER_BUTTON,        /* pointer button press/release    */
    ORIEL_EV_POINTER_MOTION,        /* pointer move (abs or rel)       */
    ORIEL_EV_SURFACE_MAP,           /* new window wants mapping        */
    ORIEL_EV_SURFACE_UNMAP,         /* window withdrawn                */
    ORIEL_EV_SURFACE_DESTROY,       /* window gone                     */
    ORIEL_EV_SURFACE_GEOM,          /* client-side geometry change     */
    ORIEL_EV_SURFACE_TITLE,         /* WM_NAME / title changed         */
    ORIEL_EV_SURFACE_APPID,         /* class / app-id changed          */
    ORIEL_EV_SURFACE_STATE,         /* fullscreen/urgent/above/below   */
    ORIEL_EV_FOCUS_IN,
    ORIEL_EV_FOCUS_OUT,
    ORIEL_EV_OUTPUT_ADD,
    ORIEL_EV_OUTPUT_REMOVE,
    ORIEL_EV_OUTPUT_MODE,           /* mode/geometry changed           */
    ORIEL_EV_SCREENSAVER,           /* idle/lock notification          */
    ORIEL_EV_SESSION,               /* logind-ish session events       */
    ORIEL_EV_TRAY_ADD,              /* tray icon docked (u.geom = size) */
    ORIEL_EV_TRAY_REMOVE,           /* tray icon gone                  */
    ORIEL_EV_TRAY_UPDATE,           /* tray icon resized               */
    ORIEL_EV_NOTIFY_ADD,            /* notification shown (u.notify)   */
    ORIEL_EV_NOTIFY_UPDATE,         /* notification replaced           */
    ORIEL_EV_NOTIFY_REMOVE,         /* notification closed/expired     */
    ORIEL_EV_DND_ENTER,             /* drag entered (u.dnd_types)      */
    ORIEL_EV_DND_POSITION,          /* drag moved over us (u.dnd)      */
    ORIEL_EV_DND_LEAVE,             /* drag left without dropping      */
    ORIEL_EV_DND_DROP,              /* data dropped (u.dnd_drop)       */
    ORIEL_EV_DND_DATA,              /* requested drop data arrived     */
    ORIEL_EV_DND_STATUS,            /* source: target's reply (u.dnd)  */
    ORIEL_EV_DND_FINISHED,          /* source: transfer complete       */
    ORIEL_EV_USER,                  /* user-defined event slot         */
    /* Membership (API.md 6): appended per the event.h contract --
     * never renumbered.  The workspace/output ids ride the universal
     * fields (surface / output); u.membership carries old ids. */
    ORIEL_EV_SURFACE_WORKSPACE,     /* surface joined another workspace */
    ORIEL_EV_SURFACE_OUTPUT,        /* surface's output changed         */
    ORIEL_EV_OUTPUT_WORKSPACE,     /* output shows another workspace   */
    ORIEL_EV_SURFACE_REQUEST,      /* u.request: client asks the DE    */
    ORIEL_EV_SESSION_REQUEST,      /* u.request: session-scoped ask    */
    /* Phase 2 ICCCM 4.3: another WM took the WM_Sn manager selection
     * from us (a --replace takeover).  The backend has released the
     * root redirect; a DE that wants to survive should save state
     * and exit (or continue unmanaged).  u.session.code is set. */
    ORIEL_EV_WM_REPLACED,
} oriel_event_type;

/* Universal event passed to handlers. */
/* ---- Request events (API.md 4): the WM says yes or no -------------- */

typedef enum {
    ORIEL_REQUEST_FULLSCREEN,       /* state kind: carries an action    */
    ORIEL_REQUEST_MAXIMIZE,         /* state kind: carries an action    */
    ORIEL_REQUEST_STICKY,           /* state kind: carries an action    */
    ORIEL_REQUEST_ABOVE,            /* state kind: carries an action    */
    ORIEL_REQUEST_BELOW,            /* state kind: carries an action    */
    ORIEL_REQUEST_ATTENTION,        /* state kind: keep-on-top urgency */
    ORIEL_REQUEST_MINIMIZE,
    ORIEL_REQUEST_ACTIVATE,         /* "focus me"                       */
    ORIEL_REQUEST_CLOSE,            /* "close me politely"              */
    ORIEL_REQUEST_MOVE,             /* begin interactive move drag     */
    ORIEL_REQUEST_RESIZE,           /* begin interactive resize drag    */
    ORIEL_REQUEST_GEOMETRY,         /* client proposes its own geometry */
    ORIEL_REQUEST_MOVE_TO_WORKSPACE, /* + ws (workspace index)          */
    ORIEL_REQUEST_SWITCH_WORKSPACE,  /* session-scoped, + ws            */
} oriel_request_kind;

/* State requests (fullscreen, maximize, sticky, above, below,
 * demands-attention) say what to do with the state -- exactly the
 * EWMH _NET_WM_STATE actions.  Non-state kinds ignore the action. */
typedef enum {
    ORIEL_REQUEST_TOGGLE = 0,
    ORIEL_REQUEST_ON,
    ORIEL_REQUEST_OFF,
} oriel_request_action;

/* Resize edges, xdg_toplevel-style, combinable (move ignores them). */
enum {
    ORIEL_EDGE_TOP    = 1,
    ORIEL_EDGE_BOTTOM = 2,
    ORIEL_EDGE_LEFT   = 4,
    ORIEL_EDGE_RIGHT  = 8,
};

typedef struct oriel_request {
    oriel_request_kind    kind;
    oriel_request_action  action;   /* state requests only             */
    uint32_t              serial;  /* the triggering input, 0 unknown */
    uint64_t              out;     /* FULLSCREEN's output id, 0 any   */
    int32_t               x, y, w, h;   /* GEOMETRY                    */
    uint32_t              edges;   /* RESIZE                          */
    int32_t               ws;      /* MOVE_TO_WORKSPACE/SWITCH: index  */
} oriel_request;

/* ---- events --------------------------------------------------------- */

typedef struct oriel_event {
    oriel_event_type type;
    oriel_surface_id surface;   /* surface concerned (0 when none)   */
    uint64_t output;            /* output id concerned (0 when none)  */
    union {
        oriel_key_event      key;
        oriel_pointer_event  pointer;
        struct {                /* for GEOM: new x,y,w,h */
            int32_t x, y, w, h;
        } geom;
        struct {                /* membership events: the OLD ids */
            int32_t workspace;  /*   old workspace index (-1 none)  */
            uint64_t output;    /*   old output id (0 none)          */
        } membership;
        oriel_request request;    /* SURFACE/SESSION_REQUEST (§4)     */
        struct {                /* for STATE: bitfield of state flags */
            uint32_t flags;
        } state;
        /* ---- drag-and-drop (XDND) ---- */
        struct {                /* DND_ENTER: offered types */
            const char *const *types;   /* MIME names, NULL-terminated */
            uint32_t ntypes;
        } dnd_types;
        oriel_dnd_action action; /* DND_STATUS/FINISHED (source side) */
        struct {                /* DND_POSITION/DND_DROP (target side) */
            int32_t x, y;       /* root coordinates                    */
            oriel_dnd_action action;
            uint32_t timestamp; /* for XConvertSelection              */
        } dnd;
        struct {                /* DND_DATA: async data ready (see
                                 * oriel/x11.h dnd fetch API)          */
            const char *type;   /* MIME name the data came as          */
            const void *data;   /* center-owned bytes, dispatch only   */
            size_t len;
        } dnd_data;
        /* ---- notifications (oriel/notify.h) ---- */
        struct {                /* NOTIFY_ADD/UPDATE/REMOVE */
            const struct oriel_notification *n; /* center-owned, valid
                                                 * only during dispatch */
            uint32_t reason;    /* REMOVE: 0 = closed by the DE/app,
                                 *          1 = expired by timeout      */
        } notify;
        /* ---- seat/session (oriel/seat.h) ---- */
        struct {                /* SESSION: what changed */
            uint32_t what;      /* ORIEL_SESSION_* flags (seat.h)     */
            bool     active;    /* new state (VT active, unlocked)    */
            int32_t  vt;        /* VT number when ORIEL_SESSION_VT    */
        } session;
    } u;
} oriel_event;

/* Notification urgency levels (oriel_notify_*). */
typedef enum {
    ORIEL_NOTIFY_LOW = 0,
    ORIEL_NOTIFY_NORMAL = 1,
    ORIEL_NOTIFY_CRITICAL = 2,
} oriel_notify_urgency;

/* Forward declaration: the notify payload struct lives in oriel/notify.h;
 * events only carry a const pointer so the header stays self-contained. */
struct oriel_notification;

/* Introspection: stable lowercase name of an event type ("key",
 * "surface-map", ...; "unknown" for invalid values).  Useful for logs
 * and IPC.  Defined in src/core/event.c. */
const char *oriel_event_type_name(oriel_event_type t);

/* Surface state flags (ORIEL_EV_SURFACE_STATE). */
enum {
    ORIEL_STATE_FULLSCREEN = 1 << 0,
    ORIEL_STATE_URGENT     = 1 << 1,
    ORIEL_STATE_ABOVE      = 1 << 2,
    ORIEL_STATE_BELOW      = 1 << 3,
    ORIEL_STATE_HIDDEN     = 1 << 4,
    ORIEL_STATE_MAXIMIZED  = 1 << 5,
};

#ifdef __cplusplus
}
#endif

#endif
