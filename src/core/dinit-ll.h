#ifndef DINIT_LL_INCLUDED
#define DINIT_LL_INCLUDED 1

/* Simple single- and doubly-linked list implementation, where the contained element includes the
 * list node. This allows a single item to be a member of several different kinds of list, without
 * requiring dynamic allocation of nodes for the different lists.
 *
 * Callers embed the node directly in the element struct and pass the byte offset of the
 * node as node_offset.
 *
 * SPDX-License-Identifier: 0BSD
 * Copyright (c) 2026 hanyu14421.
 */

#include <stdbool.h>
#include <stddef.h>

/* Doubly-linked list node. Embed this in the element struct. */
typedef struct dc23_dll_node {
    void *next;
    void *prev;
} dc23_dll_node_t;

/* Singly-linked list node. Embed this in the element struct. */
typedef struct dc23_sll_node {
    void *next;
} dc23_sll_node_t;

/* Doubly-linked list handle. The list is circular: the tail is first->prev.  An empty list is
 * represented by first == nullptr. */
typedef struct dc23_dlist {
    void *first;
} dc23_dlist_t;

static inline void dlist_init(dc23_dlist_t *list)
{
    list->first = nullptr;
}

static inline void dlist_node_init(dc23_dll_node_t *node)
{
    node->next = nullptr;
    node->prev = nullptr;
}

static inline bool dlist_is_empty(const dc23_dlist_t *list)
{
    return list->first == nullptr;
}

static inline dc23_dll_node_t *node_from_elem(void *elem, size_t node_offset)
{
    return (dc23_dll_node_t *)((char *)elem + node_offset);
}

static inline dc23_sll_node_t *snode_from_elem(void *elem, size_t node_offset)
{
    return (dc23_sll_node_t *)((char *)elem + node_offset);
}

/* Read-only views of the embedded node. The queued checks take a const element and only read
 * `next`; rather than casting the const away, derive a const pointer to the embedded node
 * directly. Each helper keeps the node's real type (lld for dc23_dlist, lls for dc23_slist): reading a
 * node through the wrong struct type is a type-based-alias-analysis violation, which at -O2
 * makes the read miss a preceding write through the right type. */
static inline const dc23_dll_node_t *node_from_elem_const(const void *elem, size_t node_offset)
{
    return (const dc23_dll_node_t *)((const char *)elem + node_offset);
}

static inline const dc23_sll_node_t *snode_from_elem_const(const void *elem, size_t node_offset)
{
    return (const dc23_sll_node_t *)((const char *)elem + node_offset);
}

/* Return true if the node is currently linked (next != nullptr). */
static inline bool dlist_node_is_queued(const void *elem, size_t node_offset)
{
    return node_from_elem_const(elem, node_offset)->next != nullptr;
}

/* Append element to the tail of a doubly-linked list.
 * node_offset is the offset of the embedded dc23_dll_node_t within the element type. */
static inline void dlist_append(dc23_dlist_t *list, void *elem, size_t node_offset)
{
    dc23_dll_node_t *node = node_from_elem(elem, node_offset);
    if (list->first == nullptr) {
        list->first = elem;
        node->next = elem;
        node->prev = elem;
    }
    else {
        void *first = list->first;
        dc23_dll_node_t *dc23_first_node = node_from_elem(first, node_offset);
        void *tail = dc23_first_node->prev;
        dc23_dll_node_t *tail_node = node_from_elem(tail, node_offset);
        node->next = first;
        node->prev = tail;
        tail_node->next = elem;
        dc23_first_node->prev = elem;
    }
}

/* Return the tail element, or nullptr if the list is empty. */
static inline void *dlist_tail(const dc23_dlist_t *list, size_t node_offset)
{
    if (list->first == nullptr) {
        return nullptr;
    }
    return node_from_elem(list->first, node_offset)->prev;
}

/* Remove and return the element at the front of the list. */
static inline void *dlist_pop_front(dc23_dlist_t *list, size_t node_offset)
{
    void *r = list->first;
    if (r == nullptr) return nullptr;
    dc23_dll_node_t *dc23_first_node = node_from_elem(r, node_offset);
    if (dc23_first_node->next == r) {
        dc23_first_node->next = nullptr;
        dc23_first_node->prev = nullptr;
        list->first = nullptr;
    }
    else {
        void *next = dc23_first_node->next;
        dc23_dll_node_t *next_node = node_from_elem(next, node_offset);
        void *tail = dc23_first_node->prev;
        dc23_dll_node_t *tail_node = node_from_elem(tail, node_offset);
        next_node->prev = tail;
        tail_node->next = next;
        list->first = next;
        dc23_first_node->next = nullptr;
        dc23_first_node->prev = nullptr;
    }
    return r;
}

/* Unlink an element from a doubly-linked list. */
static inline void dlist_unlink(dc23_dlist_t *list, void *elem, size_t node_offset)
{
    dc23_dll_node_t *node = node_from_elem(elem, node_offset);
    if (list->first == elem) {
        list->first = node->next;
        if (list->first == elem) {
            list->first = nullptr;
        }
    }
    if (node->next != nullptr) {
        dc23_dll_node_t *next_node = node_from_elem(node->next, node_offset);
        next_node->prev = node->prev;
    }
    if (node->prev != nullptr) {
        dc23_dll_node_t *prev_node = node_from_elem(node->prev, node_offset);
        prev_node->next = node->next;
    }
    node->next = nullptr;
    node->prev = nullptr;
}

/* Singly-linked list handle. */
typedef struct dc23_slist {
    void *first;
} dc23_slist_t;

static inline void slist_init(dc23_slist_t *list)
{
    list->first = nullptr;
}

static inline bool slist_is_empty(const dc23_slist_t *list)
{
    return list->first == nullptr;
}

static inline bool slist_node_is_queued(const void *elem, size_t node_offset)
{
    return snode_from_elem_const(elem, node_offset)->next != nullptr;
}

/* Insert at the front of a singly-linked list. */
static inline void slist_insert(dc23_slist_t *list, void *elem, size_t node_offset)
{
    dc23_sll_node_t *node = snode_from_elem(elem, node_offset);
    if (list->first == nullptr) {
        node->next = elem;
    }
    else {
        node->next = list->first;
    }
    list->first = elem;
}

/* Remove and return the element at the front of the list. */
static inline void *slist_pop_front(dc23_slist_t *list, size_t node_offset)
{
    void *r = list->first;
    if (r == nullptr) return nullptr;
    dc23_sll_node_t *node = snode_from_elem(r, node_offset);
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

#endif
