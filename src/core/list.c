/* Intrusive doubly-linked list — see include/oriel/list.h.
 *
 * The whole container is the two pointers inside each node; there is
 * nothing to allocate and nothing to invalidate.  An empty list is a
 * link pointing at itself, so head insertion and end-of-list checks are
 * the same test everywhere.
 */
#include "oriel/list.h"

void oriel_list_init(oriel_list *l)
{
    l->prev = l;
    l->next = l;
}

bool oriel_list_empty(const oriel_list *l)
{
    return l->next == l;
}

void oriel_list_append(oriel_list *l, oriel_list_link *n)
{
    /* Tail insert: l->prev <-> n <-> l. */
    n->next = l;
    n->prev = l->prev;
    l->prev->next = n;
    l->prev = n;
}

void oriel_list_prepend(oriel_list *l, oriel_list_link *n)
{
    /* Head insert: l <-> n <-> old first. */
    n->prev = l;
    n->next = l->next;
    l->next->prev = n;
    l->next = n;
}

void oriel_list_unlink(oriel_list_link *n)
{
    /* Works on a detached node too: unlinking leaves it pointing at
     * itself, which is the "empty list" shape, so a second unlink (or
     * unlink of a never-linked node) is harmless. */
    n->prev->next = n->next;
    n->next->prev = n->prev;
    n->prev = n;
    n->next = n;
}

void oriel_list_move(oriel_list *l, oriel_list_link *n)
{
    /* Move == unlink (no-op when detached) + append; a node moving
     * within its own list lands at the tail, which is what focus-ring
     * rotation and workspace reordering want. */
    oriel_list_unlink(n);
    oriel_list_append(l, n);
}

size_t oriel_list_len(const oriel_list *l)
{
    size_t n = 0;
    oriel_list_link *p;
    oriel_list_foreach(l, p)
        n++;
    return n;
}
