#define _GNU_SOURCE // asprintf
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "generator.h"
#include "kfmon.h"
#include "nickelmenu.h"
#include "util.h"

NM_GENERATOR_(_test) {
    if (time_in_out->tv_sec || time_in_out->tv_nsec) {
        nm_err_set(NULL);
        return NULL; // updates not supported (or needed, for that matter)
    }

    char *tmp;
    long n = strtol(arg, &tmp, 10);
    NM_CHECK(NULL, *arg && !*tmp && n >= 0 && n <= 10, "invalid count '%s': must be an integer from 1-10", arg);

    if (n == 0) {
        *sz_out = 0;
        nm_err_set(NULL);
        return NULL;
    }

    nm_menu_item_t **items = calloc(n, sizeof(nm_menu_item_t*));
    NM_CHECK(NULL, items, "could not allocate memory for the items");
    for (size_t i = 0; i < (size_t)(n); i++) {
        char lbl[32];
        snprintf(lbl, sizeof(lbl), "Generated %zu", i+1);
        if (!(items[i] = nm_menu_item_new(lbl, NM_ACTION(dbg_msg), "Pressed"))) {
            nm_menu_items_free(items, i);
            NM_ERR_RET(NULL, "could not allocate memory for the items");
        }
    }

    clock_gettime(CLOCK_REALTIME, time_in_out); // note: any nonzero value would work, but this generator is for testing and as an example

    *sz_out = n;
    nm_err_set(NULL);
    return items;
}

NM_GENERATOR_(_test_time) {
    if (arg && *arg)
        NM_ERR_RET(NULL, "_test_time does not accept any arguments");

    // note: this used as an example and for testing

    NM_LOG("_test_time: checking for updates");

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);

    struct tm lt;
    localtime_r(&ts.tv_sec, &lt);

    if (time_in_out->tv_sec && ts.tv_sec - time_in_out->tv_sec < 10) {
        NM_LOG("_test_time: last update is nonzero and last update time is < 10s, skipping");
        nm_err_set(NULL);
        return NULL;
    }

    NM_LOG("_test_time: updating");

    // note: you'd usually do the slower logic here

    char lbl[32];
    snprintf(lbl, sizeof(lbl), "%d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
    nm_menu_item_t **items = calloc(1, sizeof(nm_menu_item_t*));
    NM_CHECK(NULL, items, "could not allocate memory for the items");
    if (!(items[0] = nm_menu_item_new(lbl, NM_ACTION(dbg_msg), "It worked!"))) {
        free(items);
        NM_ERR_RET(NULL, "could not allocate memory for the items");
    }

    time_in_out->tv_sec = ts.tv_sec;

    *sz_out = 1;
    nm_err_set(NULL);
    return items;
}

NM_GENERATOR_(kfmon) {
    struct stat sb;
    if (stat(KFMON_IPC_SOCKET, &sb))
        NM_ERR_RET(NULL, "error checking '%s': stat: %m", KFMON_IPC_SOCKET);

    if (time_in_out->tv_sec == sb.st_mtim.tv_sec && time_in_out->tv_nsec == sb.st_mtim.tv_nsec) {
        nm_err_set(NULL);
        return NULL;
    }

    // Default with no arg or an empty arg is to request a gui-listing
    const char *kfmon_cmd = NULL;
    if (!arg || !*arg || !strcmp(arg, "gui")) {
        kfmon_cmd = "gui-list";
    } else if (!strcmp(arg, "all")) {
        kfmon_cmd = "list";
    } else {
        NM_ERR_RET(NULL, "invalid argument '%s': if specified, must be either gui or all", arg);
    }

    // We'll want to retrieve our watch list in there.
    kfmon_watch_list_t list = { 0 };
    int status = nm_kfmon_list_request(kfmon_cmd, &list);

    // If there was an error, handle it now.
    if (nm_kfmon_error_handler(status)) {
        kfmon_teardown_list(&list); // a failed reply can leave some parsed watches behind
        return NULL; // the error will be passed on
    }

    // Handle an empty listing safely. Update the time so the items generated
    // for the previous listing, if any, are removed.
    if (list.count == 0) {
        kfmon_teardown_list(&list);
        *time_in_out = sb.st_mtim;
        *sz_out = 0;
        nm_err_set(NULL);
        return NULL;
    }

    // And now we can start populating an array of nm_menu_item_t :)
    nm_menu_item_t **items = calloc(list.count, sizeof(nm_menu_item_t*));
    if (!items) {
        kfmon_teardown_list(&list);
        NM_ERR_RET(NULL, "could not allocate memory for the items");
    }

    // Walk the list to populate the items array
    size_t i = 0;
    for (kfmon_watch_node_t *node = list.head; node != NULL; node = node->next) {
        if (!(items[i] = nm_menu_item_new(node->watch.label, NM_ACTION(kfmon), node->watch.filename))) {
            nm_menu_items_free(items, i);
            kfmon_teardown_list(&list);
            NM_ERR_RET(NULL, "could not allocate memory for the items");
        }
        i++;
    }
    *sz_out = i;

    // Destroy the list now that we've dumped it into an array of nm_menu_item_t
    kfmon_teardown_list(&list);

    *time_in_out = sb.st_mtim;
    nm_err_set(NULL);
    return items;
}
