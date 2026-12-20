#define _GNU_SOURCE
#include <errno.h>
#include <linux/limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "kfmon.h"
#include "kfmon_helpers.h"
#include "util.h"

// Free all resources allocated by a list and its nodes
inline void kfmon_teardown_list(kfmon_watch_list_t *list) {
    kfmon_watch_node_t *node = list->head;
    while (node) {
        kfmon_watch_node_t *p = node->next;
        free(node->watch.filename);
        free(node->watch.label);
        free(node);
        node = p;
    }
    free(list->pending);
    // Don't leave dangling pointers
    list->head        = NULL;
    list->tail        = NULL;
    list->pending     = NULL;
    list->pending_len = 0U;
    list->count       = 0U;
    list->received    = false;
}

// Allocate a single new node to the list
inline int kfmon_grow_list(kfmon_watch_list_t *list) {
    kfmon_watch_node_t *prev = list->tail;
    kfmon_watch_node_t *node = calloc(1, sizeof(*node));
    if (!node) {
        return KFMON_IPC_CALLOC_FAILURE;
    }
    list->count++;

    // Update the head if this is the first node
    if (!list->head) {
        list->head = node;
    }
    // Update the tail pointer
    list->tail = node;
    // If there was a previous node, link the two together
    if (prev) {
        prev->next = node;
    }

    return EXIT_SUCCESS;
}

// Handle replies from the IPC socket
static int handle_reply(int data_fd, void *data __attribute__((unused))) {
    // Eh, recycle PIPE_BUF, it should be more than enough for our needs.
    char buf[PIPE_BUF] = { 0 };

    // We don't actually know the size of the reply, so, best effort here.
    ssize_t len = xread(data_fd, buf, sizeof(buf));
    if (len < 0) {
        // Only actual failures are left, xread handles the rest
        return KFMON_IPC_REPLY_READ_FAILURE;
    }

    // If there's actually nothing to read (EoF), abort.
    if (len == 0) {
        return KFMON_IPC_ENODATA;
    }

    // Check the reply for failures
    if (!strncmp(buf, "ERR_INVALID_ID", 14)) {
        return KFMON_IPC_ERR_INVALID_ID;
    } else if (!strncmp(buf, "WARN_ALREADY_RUNNING", 20)) {
        return KFMON_IPC_WARN_ALREADY_RUNNING;
    } else if (!strncmp(buf, "WARN_SPAWN_BLOCKED", 18)) {
        return KFMON_IPC_WARN_SPAWN_BLOCKED;
    } else if (!strncmp(buf, "WARN_SPAWN_INHIBITED", 20)) {
        return KFMON_IPC_WARN_SPAWN_INHIBITED;
    } else if (!strncmp(buf, "ERR_REALLY_MALFORMED_CMD", 24)) {
        return KFMON_IPC_ERR_REALLY_MALFORMED_CMD;
    } else if (!strncmp(buf, "ERR_MALFORMED_CMD", 17)) {
        return KFMON_IPC_ERR_MALFORMED_CMD;
    } else if (!strncmp(buf, "ERR_INVALID_CMD", 15)) {
        return KFMON_IPC_ERR_INVALID_CMD;
    } else if (!strncmp(buf, "OK", 2)) {
        return EXIT_SUCCESS;
    } else {
        return KFMON_IPC_UNKNOWN_REPLY;
    }

    // We're not done until we've got a reply we're satisfied with...
    return KFMON_IPC_EAGAIN;
}

// Parse a single line of a 'list' reply and append it to the list
static int parse_list_line(kfmon_watch_list_t *list, char *line) {
    NM_LOG("Parsing reply line: `%s`", line);
    // NOTE: Format is:
    //       id:filename:label or id:filename for watches without a label
    //       We don't care about id, as it potentially won't be stable across the full powercycle,
    //       filename is what we pass verbatim to a kfmon action
    //       label is our action's lbl (use filename if NULL)
    char *watch_idx = strsep(&line, ":");
    if (!watch_idx) {
        return KFMON_IPC_LIST_PARSE_FAILURE;
    }
    char *filename = strsep(&line, ":");
    if (!filename) {
        return KFMON_IPC_LIST_PARSE_FAILURE;
    }
    // Final separator is optional, if it's not there, there's no label, use the filename instead.
    char *label = strsep(&line, ":");

    // Make room for a new node
    if (kfmon_grow_list(list) != EXIT_SUCCESS) {
        return KFMON_IPC_CALLOC_FAILURE;
    }
    // Use it
    kfmon_watch_node_t *node = list->tail;

    node->watch.idx      = (uint8_t) strtoul(watch_idx, NULL, 10);
    node->watch.filename = strdup(filename);
    node->watch.label    = label ? strdup(label) : strdup(filename);
    if (!node->watch.filename || !node->watch.label) {
        return KFMON_IPC_CALLOC_FAILURE;
    }
    return EXIT_SUCCESS;
}

// Handle replies from a 'list' command
// NOTE: Replies may be split across multiple reads (and as such, multiple handle_list_reply calls),
//       at any byte, including in the middle of a line. Bytes after the last complete line are kept
//       in list->pending until the next read. KFMon terminates a list with a NUL byte.
static int handle_list_reply(int data_fd, void *data) {
    kfmon_watch_list_t *list = (kfmon_watch_list_t*) data;

    // Read into a buffer with room for a terminating NUL, even if the read fills it.
    char *buf = calloc(PIPE_BUF + 1U, sizeof(*buf));
    if (!buf) {
        return KFMON_IPC_CALLOC_FAILURE;
    }

    // Until proven otherwise...
    int status = EXIT_SUCCESS;

    // We don't actually know the size of the reply, so, best effort here.
    ssize_t len = xread(data_fd, buf, PIPE_BUF);
    if (len < 0) {
        // Only actual failures are left, xread handles the rest
        status = KFMON_IPC_REPLY_READ_FAILURE;
        goto cleanup;
    }

    // If there's actually nothing to read (EoF), abort.
    if (len == 0) {
        status = KFMON_IPC_ENODATA;
        goto cleanup;
    }

    // The only valid reply for list is... a list ;).
    // Only the start of the reply can be a status message.
    if (!list->received) {
        if (!strncmp(buf, "ERR_INVALID_CMD", 15)) {
            status = KFMON_IPC_ERR_INVALID_CMD;
            goto cleanup;
        } else if ((!strncmp(buf, "WARN_", 5)) ||
                   (!strncmp(buf, "ERR_", 4)) ||
                   (!strncmp(buf, "OK", 2))) {
            status = KFMON_IPC_UNKNOWN_REPLY;
            goto cleanup;
        }
        list->received = true;
    }

    // The final byte of the list is a NUL. Check it before parsing, which modifies the data.
    bool eot = buf[len - 1] == '\0';

    // Keep some minimal debug logging around, just in case...
    NM_LOG("Got a %zd bytes reply from KFMon (%s an EoT marker)", len, eot ? "with" : "*without*");

    // Join this read with the incomplete line from the previous one.
    // Anything after a NUL is not part of the list.
    size_t chunk_len = strnlen(buf, (size_t) len);
    char  *joined    = realloc(list->pending, list->pending_len + chunk_len + 1U);
    if (!joined) {
        status = KFMON_IPC_CALLOC_FAILURE;
        goto cleanup;
    }
    memcpy(joined + list->pending_len, buf, chunk_len);
    joined[list->pending_len + chunk_len] = '\0';
    list->pending     = joined;
    list->pending_len += chunk_len;

    // Parse every complete line
    char *line = list->pending;
    char *nl;
    while ((nl = strchr(line, '\n')) != NULL) {
        *nl = '\0';
        if (*line != '\0') {
            status = parse_list_line(list, line);
            if (status != EXIT_SUCCESS) {
                goto cleanup;
            }
        }
        line = nl + 1;
    }

    if (eot) {
        // The list is complete, so whatever is left is its last line.
        if (*line != '\0') {
            status = parse_list_line(list, line);
            if (status != EXIT_SUCCESS) {
                goto cleanup;
            }
        }
        free(list->pending);
        list->pending     = NULL;
        list->pending_len = 0U;
        status            = EXIT_SUCCESS;
    } else {
        // Keep the incomplete line for the next read.
        size_t rest = strlen(line);
        memmove(list->pending, line, rest + 1U);
        list->pending_len = rest;
        status            = KFMON_IPC_EAGAIN;
    }

cleanup:
    free(buf);
    return status;
}

// Connect to KFMon's IPC socket. Returns error code, store data fd by ref.
static int connect_to_kfmon_socket(int *restrict data_fd) {
    // Setup the local socket
    if ((*data_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) == -1) {
        return KFMON_IPC_SOCKET_FAILURE;
    }

    struct sockaddr_un sock_name = { 0 };
    sock_name.sun_family         = AF_UNIX;
    strncpy(sock_name.sun_path, KFMON_IPC_SOCKET, sizeof(sock_name.sun_path) - 1);

    // Connect to IPC socket, retrying safely on EINTR (c.f., http://www.madore.org/~david/computers/connect-intr.html)
    while (connect(*data_fd, (const struct sockaddr*) &sock_name, sizeof(sock_name)) == -1 && errno != EISCONN) {
        if (errno != EINTR) {
            return KFMON_IPC_CONNECT_FAILURE;
        }
    }

    // Wheee!
    return EXIT_SUCCESS;
}

// Send a packet to KFMon over the wire (payload *MUST* be NUL-terminated to avoid truncation, and len *MUST* include that NUL).
static int send_packet(int data_fd, const char *restrict payload, size_t len) {
    // Send it (w/ a NUL)
    if (send_in_full(data_fd, payload, len) < 0) {
        // Only actual failures are left
        if (errno == EPIPE) {
            return KFMON_IPC_EPIPE;
        } else {
            return KFMON_IPC_SEND_FAILURE;
        }
    }

    // Wheee!
    return EXIT_SUCCESS;
}

// Send the requested IPC command:arg pair (or command alone if arg is NULL)
static int send_ipc_command(int data_fd, const char *restrict ipc_cmd, const char *restrict ipc_arg) {
    char buf[256] = { 0 };
    // snprintf returns the number of bytes it *would* have written, not the number actually written.
    // We must check for truncation before using packet_len as the send length.
    int packet_len = ipc_arg
        ? snprintf(buf, sizeof(buf), "%s:%s", ipc_cmd, ipc_arg)
        : snprintf(buf, sizeof(buf), "%s", ipc_cmd);
    if (packet_len < 0 || (size_t) packet_len >= sizeof(buf)) {
        return KFMON_IPC_SEND_FAILURE;
    }
    // Send it (w/ a NUL)
    return send_packet(data_fd, buf, (size_t) (packet_len + 1));
}

// Poll the IPC socket for potentially *multiple* replies to a single command, timeout after attempts * timeout (ms)
static int wait_for_replies(int data_fd, int timeout, size_t attempts, ipc_handler_t reply_handler, void **data) {
    int status = EXIT_SUCCESS;

    struct pollfd pfd = { 0 };
    // Data socket
    pfd.fd     = data_fd;
    pfd.events = POLLIN;

    // Here goes... We'll wait for <attempts> windows of <timeout>ms
    size_t retry = 0U;
    while (1) {
        int poll_num = poll(&pfd, 1, timeout);
        if (poll_num == -1) {
            if (errno == EINTR) {
                continue;
            }
            return KFMON_IPC_POLL_FAILURE;
        }

        if (poll_num > 0) {
            if (pfd.revents & POLLIN) {
                // There was a reply from the socket
                int reply = reply_handler(data_fd, data);
                if (reply != EXIT_SUCCESS) {
                    // If the remote closed the connection, we get POLLIN|POLLHUP w/ EoF ;).
                    if (pfd.revents & POLLHUP) {
                        // Flag that as an error
                        status = KFMON_IPC_EPIPE;
                    } else {
                        if (reply == KFMON_IPC_EAGAIN) {
                            // We're expecting more stuff to read, keep going.
                            continue;
                        } else {
                            // Something went wrong when handling the reply, pass the error as-is
                            status = reply;
                        }
                    }
                    // We're obviously done if something went wrong.
                    break;
                } else {
                    // We break on success, too, as we only need to send a single command.
                    status = EXIT_SUCCESS;
                    break;
                }
            }

            // Remote closed the connection
            if (pfd.revents & POLLHUP) {
                // Flag that as an error
                status = KFMON_IPC_EPIPE;
                break;
            }

            // Socket error (e.g., ECONNRESET): poll would keep reporting it, so bail out
            if (pfd.revents & POLLERR) {
                status = KFMON_IPC_EPIPE;
                break;
            }

            // Invalid fd: poll would keep reporting it, so bail out
            if (pfd.revents & POLLNVAL) {
                errno = EBADF;
                status = KFMON_IPC_POLL_FAILURE;
                break;
            }

            // Spurious wakeup with no actionable event: count it as an attempt,
            // so we can never spin forever.
            retry++;
        }

        if (poll_num == 0) {
            // Timed out, increase the retry counter
            retry++;
        }

        // Drop the axe after the final attempt
        if (retry >= attempts) {
            status = KFMON_IPC_ETIMEDOUT;
            break;
        }
    }

    return status;
}

// Handle a simple KFMon IPC request
int nm_kfmon_simple_request(const char *restrict ipc_cmd, const char *restrict ipc_arg) {
    // Assume everything's peachy until shit happens...
    int status = EXIT_SUCCESS;

    int data_fd = -1;
    // Attempt to connect to KFMon...
    // As long as KFMon is up, has very little chance to fail, even if the connection backlog is full.
    status = connect_to_kfmon_socket(&data_fd);
    // If it failed, return early
    if (status != EXIT_SUCCESS) {
        return status;
    }

    // Attempt to send the specified command in full over the wire
    status = send_ipc_command(data_fd, ipc_cmd, ipc_arg);
    // If it failed, return early, after closing the socket
    if (status != EXIT_SUCCESS) {
        close(data_fd);
        return status;
    }

    // We'll be polling the socket for a reply, this'll make things neater, and allows us to abort on timeout,
    // in the unlikely event there's already an IPC session being handled by KFMon,
    // in which case the reply would be delayed by an undeterminate amount of time (i.e., until KFMon gets to it).
    // Here, we'll want to timeout after 2s
    ipc_handler_t handler = &handle_reply;
    status = wait_for_replies(data_fd, 500, 4, handler, NULL);
    // NOTE: We happen to be done with the connection right now.
    //       But if we still needed it, KFMON_IPC_POLL_FAILURE would warrant an early abort w/ a forced close().

    // Bye now!
    close(data_fd);
    return status;
}

// Handle a list request for the KFMon generator
int nm_kfmon_list_request(const char *restrict ipc_cmd, kfmon_watch_list_t *list) {
    // Assume everything's peachy until shit happens...
    int status = EXIT_SUCCESS;

    int data_fd = -1;
    // Attempt to connect to KFMon...
    // As long as KFMon is up, has very little chance to fail, even if the connection backlog is full.
    status = connect_to_kfmon_socket(&data_fd);
    // If it failed, return early
    if (status != EXIT_SUCCESS) {
        return status;
    }

    // Attempt to send the specified command in full over the wire
    status = send_ipc_command(data_fd, ipc_cmd, NULL);
    // If it failed, return early, after closing the socket
    if (status != EXIT_SUCCESS) {
        close(data_fd);
        return status;
    }

    // We'll be polling the socket for a reply, this'll make things neater, and allows us to abort on timeout,
    // in the unlikely event there's already an IPC session being handled by KFMon,
    // in which case the reply would be delayed by an undeterminate amount of time (i.e., until KFMon gets to it).
    // Here, we'll want to timeout after 2s
    ipc_handler_t handler = &handle_list_reply;
    status = wait_for_replies(data_fd, 500, 4, handler, (void *) list);
    // NOTE: We happen to be done with the connection right now.
    //       But if we still needed it, KFMON_IPC_POLL_FAILURE would warrant an early abort w/ a forced close().

    // Bye now!
    close(data_fd);
    return status;
}

// Giant ladder of fail
bool nm_kfmon_error_handler(kfmon_ipc_errno_e status) {
    switch (status) {
        case KFMON_IPC_OK:
            return nm_err_set(NULL);
        // Fail w/ the right log message
        case KFMON_IPC_ETIMEDOUT:
            return nm_err_set("Timed out waiting for KFMon");
        case KFMON_IPC_EPIPE:
            return nm_err_set("KFMon closed the connection");
        case KFMON_IPC_ENODATA:
            return nm_err_set("No more data to read");
        case KFMON_IPC_READ_FAILURE:
            // NOTE: Let's hope close() won't mangle errno...
            return nm_err_set("read: %m");
        case KFMON_IPC_SEND_FAILURE:
            // NOTE: Let's hope close() won't mangle errno...
            return nm_err_set("send: %m");
        case KFMON_IPC_SOCKET_FAILURE:
            return nm_err_set("Failed to create local KFMon IPC socket (socket: %m)");
        case KFMON_IPC_CONNECT_FAILURE:
            return nm_err_set("KFMon IPC is down (connect: %m)");
        case KFMON_IPC_POLL_FAILURE:
            // NOTE: Let's hope close() won't mangle errno...
            return nm_err_set("poll: %m");
        case KFMON_IPC_CALLOC_FAILURE:
            return nm_err_set("calloc: %m");
        case KFMON_IPC_REPLY_READ_FAILURE:
            // NOTE: Let's hope close() won't mangle errno...
            return nm_err_set("Failed to read KFMon's reply (%m)");
        case KFMON_IPC_LIST_PARSE_FAILURE:
            return nm_err_set("Failed to parse the list of watches (no separator found)");
        case KFMON_IPC_ERR_INVALID_ID:
            return nm_err_set("Requested to start an invalid watch index");
        case KFMON_IPC_ERR_INVALID_NAME:
            return nm_err_set("Requested to trigger an invalid watch filename (expected the basename of the image trigger)");
        case KFMON_IPC_WARN_ALREADY_RUNNING:
            return nm_err_set("Requested watch is already running");
        case KFMON_IPC_WARN_SPAWN_BLOCKED:
            return nm_err_set("A spawn blocker is currently running");
        case KFMON_IPC_WARN_SPAWN_INHIBITED:
            return nm_err_set("Spawns are currently inhibited");
        case KFMON_IPC_ERR_REALLY_MALFORMED_CMD:
            return nm_err_set("KFMon couldn't parse our command");
        case KFMON_IPC_ERR_MALFORMED_CMD:
            return nm_err_set("Bad command syntax");
        case KFMON_IPC_ERR_INVALID_CMD:
            return nm_err_set("Command wasn't recognized by KFMon");
        case KFMON_IPC_UNKNOWN_REPLY:
            return nm_err_set("We couldn't make sense of KFMon's reply");
        case KFMON_IPC_EAGAIN:
        default:
            // Should never happen
            return nm_err_set("Something went wrong");
    }
}

nm_action_result_t *nm_kfmon_return_handler(kfmon_ipc_errno_e status) {
    if (!nm_kfmon_error_handler(status))
        return nm_action_result_silent();
    return NULL;
}
