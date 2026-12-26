/* Intrusive doubly-linked list — the backbone container of Oriel.
 *
 * Every node embeds an oriel_list_link; a single object can live in
 * several lists at once (e.g. a window is in the global list, its
 * workspace list, and the focus ring).  O(1) insert/remove everywhere,
 * zero allocations per operation.
 */
#ifndef ORIEL_LIST_H
#define ORIEL_LIST_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oriel_list_link {
    struct oriel_list_link *prev, *next;
} oriel_list_link;

/* A list head is just a link pointing at itself when empty. */
typedef oriel_list_link oriel_list;

#define ORIEL_LIST_INIT(name) { .prev = &(name), .next = &(name) }
#define ORIEL_LIST(name) oriel_list name = { .prev = &(name), .next = &(name) }

/* list.c — core operations */
void oriel_list_init(oriel_list *l);
/* True when the list holds no elements. */
bool oriel_list_empty(const oriel_list *l);
/* Link a node that is not currently in any list. */
void oriel_list_append(oriel_list *l, oriel_list_link *n);
/* Insert at the head (O(1); the link must not be linked). */
void oriel_list_prepend(oriel_list *l, oriel_list_link *n);
/* Unlink n from its list (safe on any list; n is left detached). */
void oriel_list_unlink(oriel_list_link *n);
/* Move n (currently in some list, or not) into l. */
void oriel_list_move(oriel_list *l, oriel_list_link *n);
/* Number of nodes (O(n), for debug/serialization only). */
size_t oriel_list_len(const oriel_list *l);

/* Iterate: pos and tmp must be oriel_list_link pointers. */
#define oriel_list_foreach(l, pos) \
    for ((pos) = (l)->next; (pos) != (l); (pos) = (pos)->next)
#define oriel_list_foreach_safe(l, pos, tmp) \
    for ((pos) = (l)->next; (tmp) = (pos)->next, (pos) != (l); (pos) = (tmp))

/* Iterate backwards. */
#define oriel_list_foreach_reverse(l, pos) \
    for ((pos) = (l)->prev; (pos) != (l); (pos) = (pos)->prev)

/* Recover the enclosing object from a link, given the member name. */
#define oriel_list_entry(link, type, member) \
    ((type *)((char *)(link) - offsetof(type, member)))

#ifdef __cplusplus
}
#endif

#endif
