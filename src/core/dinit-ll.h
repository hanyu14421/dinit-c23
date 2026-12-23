#ifndef DINIT_LL_INCLUDED
#define DINIT_LL_INCLUDED 1

/* Simple single- and doubly-linked list implementation, where the contained element includes the
 * list node. This allows a single item to be a member of several different kinds of list, without
 * requiring dynamic allocation of nodes for the different lists.
 *
 * The C++ original used templates to extract the node from the element. In C23 callers embed the
 * node directly in the element struct and pass the byte offset of the node as node_offset.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Doubly-linked list node. Embed this in the element struct. */
typedef struct lld_node {
    void *next;
    void *prev;
} lld_node_t;

/* Singly-linked list node. Embed this in the element struct. */
typedef struct lls_node {
    void *next;
} lls_node_t;

/* Doubly-linked list handle. The list is circular: the tail is first->prev.  An empty list is
 * represented by first == nullptr. */
typedef struct dlist {
    void *first;
} dlist_t;

static inline void dlist_init(dlist_t *list)
{
    list->first = nullptr;
}

static inline void dlist_node_init(lld_node_t *node)
{
    node->next = nullptr;
    node->prev = nullptr;
}

static inline bool dlist_is_empty(const dlist_t *list)
{
    return list->first == nullptr;
}

static inline lld_node_t *node_from_elem(void *elem, size_t node_offset)
{
    return (lld_node_t *)((char *)elem + node_offset);
}

static inline lls_node_t *snode_from_elem(void *elem, size_t node_offset)
{
    return (lls_node_t *)((char *)elem + node_offset);
}

/* Read-only views of the embedded node. The queued checks take a const element and only read
 * `next`; rather than casting the const away, derive a const pointer to the embedded node
 * directly. Each helper keeps the node's real type (lld for dlist, lls for slist): reading a
 * node through the wrong struct type is a type-based-alias-analysis violation, which at -O2
 * makes the read miss a preceding write through the right type. */
static inline const lld_node_t *node_from_elem_const(const void *elem, size_t node_offset)
{
    return (const lld_node_t *)((const char *)elem + node_offset);
}

static inline const lls_node_t *snode_from_elem_const(const void *elem, size_t node_offset)
{
    return (const lls_node_t *)((const char *)elem + node_offset);
}

/* Return true if the node is currently linked (next != nullptr). */
static inline bool dlist_node_is_queued(const void *elem, size_t node_offset)
{
    return node_from_elem_const(elem, node_offset)->next != nullptr;
}

/* Prepend element to the front of a doubly-linked list. */
static inline void dlist_prepend(dlist_t *list, void *elem, size_t node_offset)
{
    lld_node_t *node = node_from_elem(elem, node_offset);
    if (list->first == nullptr) {
        list->first = elem;
        node->next = elem;
        node->prev = elem;
    }
    else {
        void *first = list->first;
        lld_node_t *first_node = node_from_elem(first, node_offset);
        void *tail = first_node->prev;
        lld_node_t *tail_node = node_from_elem(tail, node_offset);
        node->next = first;
        node->prev = tail;
        tail_node->next = elem;
        first_node->prev = elem;
        list->first = elem;
    }
}

/* Append element to the tail of a doubly-linked list.
 * node_offset is the offset of the embedded lld_node_t within the element type. */
static inline void dlist_append(dlist_t *list, void *elem, size_t node_offset)
{
    lld_node_t *node = node_from_elem(elem, node_offset);
    if (list->first == nullptr) {
        list->first = elem;
        node->next = elem;
        node->prev = elem;
    }
    else {
        void *first = list->first;
        lld_node_t *first_node = node_from_elem(first, node_offset);
        void *tail = first_node->prev;
        lld_node_t *tail_node = node_from_elem(tail, node_offset);
        node->next = first;
        node->prev = tail;
        tail_node->next = elem;
        first_node->prev = elem;
    }
}

/* Return the tail element, or nullptr if the list is empty. */
static inline void *dlist_tail(const dlist_t *list, size_t node_offset)
{
    if (list->first == nullptr) {
        return nullptr;
    }
    return node_from_elem(list->first, node_offset)->prev;
}

/* Remove and return the element at the front of the list. */
static inline void *dlist_pop_front(dlist_t *list, size_t node_offset)
{
    void *r = list->first;
    if (r == nullptr) return nullptr;
    lld_node_t *first_node = node_from_elem(r, node_offset);
    if (first_node->next == r) {
        first_node->next = nullptr;
        first_node->prev = nullptr;
        list->first = nullptr;
    }
    else {
        void *next = first_node->next;
        lld_node_t *next_node = node_from_elem(next, node_offset);
        void *tail = first_node->prev;
        lld_node_t *tail_node = node_from_elem(tail, node_offset);
        next_node->prev = tail;
        tail_node->next = next;
        list->first = next;
        first_node->next = nullptr;
        first_node->prev = nullptr;
    }
    return r;
}

/* Unlink an element from a doubly-linked list. */
static inline void dlist_unlink(dlist_t *list, void *elem, size_t node_offset)
{
    lld_node_t *node = node_from_elem(elem, node_offset);
    if (list->first == elem) {
        list->first = node->next;
        if (list->first == elem) {
            list->first = nullptr;
        }
    }
    if (node->next != nullptr) {
        lld_node_t *next_node = node_from_elem(node->next, node_offset);
        next_node->prev = node->prev;
    }
    if (node->prev != nullptr) {
        lld_node_t *prev_node = node_from_elem(node->prev, node_offset);
        prev_node->next = node->next;
    }
    node->next = nullptr;
    node->prev = nullptr;
}

/* Singly-linked list handle. */
typedef struct slist {
    void *first;
} slist_t;

static inline void slist_init(slist_t *list)
{
    list->first = nullptr;
}

static inline bool slist_is_empty(const slist_t *list)
{
    return list->first == nullptr;
}

static inline bool slist_node_is_queued(const void *elem, size_t node_offset)
{
    return snode_from_elem_const(elem, node_offset)->next != nullptr;
}

/* Insert at the front of a singly-linked list. */
static inline void slist_insert(slist_t *list, void *elem, size_t node_offset)
{
    lls_node_t *node = snode_from_elem(elem, node_offset);
    if (list->first == nullptr) {
        node->next = elem;
    }
    else {
        node->next = list->first;
    }
    list->first = elem;
}

/* Append to the end of a singly-linked list (FIFO order when paired with
 * slist_pop_front). Upstream uses std::list::push_back for its work queues. */
static inline void slist_append(slist_t *list, void *elem, size_t node_offset)
{
    lls_node_t *node = snode_from_elem(elem, node_offset);
    if (list->first == nullptr) {
        node->next = elem;
        list->first = elem;
        return;
    }

    void *cur = list->first;
    for (;;) {
        lls_node_t *cur_node = snode_from_elem(cur, node_offset);
        if (cur_node->next == list->first) break;
        cur = cur_node->next;
    }

    lls_node_t *last = snode_from_elem(cur, node_offset);
    node->next = list->first;
    last->next = elem;
}

/* Remove and return the element at the front of the list. */
static inline void *slist_pop_front(slist_t *list, size_t node_offset)
{
    void *r = list->first;
    if (r == nullptr) return nullptr;
    lls_node_t *node = snode_from_elem(r, node_offset);
    if (list->first == node->next) {
        list->first = nullptr;
        node->next = nullptr;
    }
    else {
        list->first = node->next;
        node->next = nullptr;
    }
    return r;
}

#ifdef __cplusplus
}
#endif

#endif
