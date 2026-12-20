#ifndef NM_H
#define NM_H
#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include "action.h"

#define NM_MENU_LOCATION(name) NM_MENU_LOCATION_##name

#define NM_MENU_LOCATIONS \
    X(main)               \
    X(reader)             \
    X(browser)            \
    X(library)            \
    X(selection)          \
    X(selection_search)

typedef enum {
    NM_MENU_LOCATION_NONE = 0, // to allow it to be checked with if
    #define X(name) \
    NM_MENU_LOCATION(name),
    NM_MENU_LOCATIONS
    #undef X
} nm_menu_location_t;

typedef struct nm_menu_action_t {
    char *arg;
    bool on_success;
    bool on_failure;
    nm_action_fn_t act; // can block, must return zero on success, nonzero with nm_err set on error
    struct nm_menu_action_t *next;
} nm_menu_action_t;

typedef struct {
    nm_menu_location_t loc;
    char *lbl;
    nm_menu_action_t *action;
} nm_menu_item_t;

// nm_menu_item_new allocates a menu item with no location and a single action
// which runs on both success and failure. The strings are copied. If memory
// can't be allocated, NULL is returned and nothing is leaked.
nm_menu_item_t *nm_menu_item_new(const char *lbl, nm_action_fn_t act, const char *arg);

// nm_menu_item_free frees a menu item, its label, and its actions. It does
// nothing if it is NULL.
void nm_menu_item_free(nm_menu_item_t *it);

// nm_menu_items_free frees the first n items of an array, then the array.
void nm_menu_items_free(nm_menu_item_t **items, size_t n);

#ifdef __cplusplus
}
#endif
#endif
