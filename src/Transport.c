#include "Transport.h"
#include <dispatch/dispatch.h>
#include <pwd.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static Ring producer;
static _Atomic unsigned long long producerStamp, generation;
static bool awaitingReply;

void submitPCM(const Frame *pcm, size_t count) {
    ringWrite(&producer, pcm, count);
    atomic_store_explicit(&producerStamp, clockNS(), memory_order_release);
}

void resetTransport(void) {
    atomic_store_explicit(&producerStamp, 0, memory_order_release);
    atomic_fetch_add_explicit(&generation, 1, memory_order_release);
}

static xpc_connection_t openConnection(const char *service, dispatch_queue_t queue, bool privileged) {
    xpc_connection_t connection = xpc_connection_create_mach_service(
        service, queue, privileged ? XPC_CONNECTION_MACH_SERVICE_PRIVILEGED : 0);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) { (void)event; });
    xpc_connection_resume(connection);
    return connection;
}

void startTransport(const char *service, bool privileged) {
    dispatch_queue_t queue = dispatch_queue_create(SERVICE ".producer", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t connection = openConnection(service, queue, privileged);
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0),
                              NSEC_PER_MSEC, NSEC_PER_MSEC / 8);
    __block uint64_t previousGeneration;
    __block uint64_t previousLoss;
    __block bool resetPending;
    dispatch_source_set_event_handler(timer, ^{
        const uint64_t currentGeneration = atomic_load_explicit(&generation, memory_order_acquire);
        const uint64_t stamp = atomic_load_explicit(&producerStamp, memory_order_acquire);
        bool changed = currentGeneration != previousGeneration;
        bool stale = !fresh(stamp, clockNS(), 55 * NSEC_PER_MSEC);
        uint64_t loss = atomic_load_explicit(&producer.lost, memory_order_relaxed);
        if (changed || stale || loss != previousLoss) {
            ringRead(&producer, NULL, 0, 0, 0, true);
            resetPending |= changed || loss != previousLoss;
            previousGeneration = currentGeneration;
            previousLoss = loss;
        }
        if (awaitingReply) return;
        Frame pcm[PacketFrames];
        size_t count = stale || changed ? 0 :
            ringRead(&producer, pcm, PacketFrames, 1, PacketFrames, false);
        loss = atomic_load_explicit(&producer.lost, memory_order_relaxed);
        resetPending |= loss != previousLoss;
        previousLoss = loss;
        if (!count && !resetPending) return;

        xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_uint64(message, "version", Protocol);
        xpc_dictionary_set_string(message, "op", "push");
        xpc_dictionary_set_uint64(message, "stamp", stamp);
        xpc_dictionary_set_uint64(message, "lost", loss);
        xpc_dictionary_set_bool(message, "reset", resetPending);
        if (count) xpc_dictionary_set_data(message, "pcm", pcm, count * sizeof(Frame));
        resetPending = false;
        awaitingReply = true;
        xpc_connection_send_message_with_reply(connection, message, queue, ^(xpc_object_t reply) {
            awaitingReply = false;
            if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
                ringRead(&producer, NULL, 0, 0, 0, true);
            }
        });
        xpc_release(message);
    });
    dispatch_resume(timer);
}

static uid_t consoleUID(void) {
    struct stat status;
    return stat("/dev/console", &status) == 0 ? status.st_uid : (uid_t)-1;
}

static void handlePeer(xpc_connection_t peer, dispatch_queue_t queue, uid_t driverUID, bool testing) {
    static Ring relay;
    static uint64_t stamp, driverLost, lastPull;
    static uid_t readerUID = (uid_t)-1;
    static pid_t producerPID, readerPID;
    xpc_connection_set_target_queue(peer, queue);
    xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
        const pid_t pid = xpc_connection_get_pid(peer);
        if (xpc_get_type(message) == XPC_TYPE_ERROR) {
            if (message == XPC_ERROR_CONNECTION_INVALID && (pid == producerPID || pid == readerPID)) {
                ringRead(&relay, NULL, 0, 0, 0, true);
                if (pid == producerPID) producerPID = 0;
                if (pid == readerPID) { readerPID = 0; lastPull = 0; }
            }
            return;
        }
        if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
        xpc_object_t reply = xpc_dictionary_create_reply(message);
        if (!reply) return;
        const char *op = xpc_dictionary_get_string(message, "op");
        const uid_t uid = xpc_connection_get_euid(peer);
        const uid_t console = testing ? geteuid() : consoleUID();
        const uint64_t now = clockNS();
        if (console != readerUID) {
            ringRead(&relay, NULL, 0, 0, 0, true);
            readerUID = console;
            lastPull = 0;
            readerPID = 0;
        }
        if (op && xpc_dictionary_get_uint64(message, "version") == Protocol) {
            if (!strcmp(op, "push") && (uid == driverUID || (!testing && uid == 0))) {
                size_t bytes = 0;
                const Frame *pcm = xpc_dictionary_get_data(message, "pcm", &bytes);
                const uint64_t incomingStamp = xpc_dictionary_get_uint64(message, "stamp");
                const bool live = fresh(incomingStamp, now, 65 * NSEC_PER_MSEC);
                if (producerPID != pid || !live || xpc_dictionary_get_bool(message, "reset")
                    || !fresh(stamp, now, 65 * NSEC_PER_MSEC)) {
                    ringRead(&relay, NULL, 0, 0, 0, true);
                }
                producerPID = pid;
                driverLost = xpc_dictionary_get_uint64(message, "lost");
                if (live && fresh(lastPull, now, 150 * NSEC_PER_MSEC)
                    && pcm && bytes <= PacketFrames * sizeof(Frame) && bytes % sizeof(Frame) == 0) {
                    uint64_t pending = atomic_load(&relay.write) - atomic_load(&relay.read);
                    if (pending + bytes / sizeof(Frame) > Capacity) {
                        atomic_fetch_add(&relay.lost, pending);
                        ringRead(&relay, NULL, 0, 0, 0, true);
                    }
                    ringWrite(&relay, pcm, bytes / sizeof(Frame));
                    stamp = incomingStamp;
                }
                xpc_dictionary_set_bool(reply, "ok", true);
            } else if (!strcmp(op, "pull") && uid == console && (testing || console > 0)) {
                Frame pcm[Slice];
                const bool selected = xpc_dictionary_get_bool(message, "selected");
                const bool stale = !fresh(stamp, now, 65 * NSEC_PER_MSEC);
                const bool newReader = readerPID != pid || !fresh(lastPull, now, 150 * NSEC_PER_MSEC);
                const uint64_t available = atomic_load(&relay.write) - atomic_load(&relay.read);
                const size_t aligned = (available / RealtimeFrames) * RealtimeFrames;
                const size_t limit = aligned < Slice ? aligned : Slice;
                const size_t count = ringRead(&relay, pcm, limit, RealtimeFrames, 3 * Slice,
                                              !selected || stale || newReader);
                readerPID = pid;
                lastPull = selected ? now : 0;
                if (count) {
                    xpc_dictionary_set_data(reply, "pcm", pcm, count * sizeof(Frame));
                    xpc_dictionary_set_uint64(reply, "stamp", stamp);
                }
                xpc_dictionary_set_uint64(reply, "lost", driverLost + atomic_load(&relay.lost));
                xpc_dictionary_set_bool(reply, "ok", true);
            }
        }
        xpc_connection_send_message(peer, reply);
        xpc_release(reply);
    });
    xpc_connection_resume(peer);
}

int runRelay(const char *service, bool testing) {
    struct passwd *account = testing ? NULL : getpwnam("_coreaudiod");
    if (!testing && (geteuid() != 0 || !account)) {
        fprintf(stderr, "Relay requires launchd root and the _coreaudiod account.\n");
        return 1;
    }
    uid_t driverUID = testing ? geteuid() : account->pw_uid;
    dispatch_queue_t queue = dispatch_queue_create(SERVICE ".broker", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create_mach_service(
        service, queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        if (xpc_get_type(event) == XPC_TYPE_CONNECTION) handlePeer(event, queue, driverUID, testing);
        else if (event == XPC_ERROR_CONNECTION_INVALID) {
            fprintf(stderr, "Relay could not check in with launchd.\n");
            _exit(1);
        }
    });
    xpc_connection_resume(listener);
    dispatch_main();
}

xpc_connection_t openReader(const char *service, bool privileged) {
    return openConnection(service, NULL, privileged);
}

int pullPCM(xpc_connection_t connection, Frame frames[Slice], uint64_t *lost, bool selected) {
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(message, "version", Protocol);
    xpc_dictionary_set_string(message, "op", "pull");
    xpc_dictionary_set_bool(message, "selected", selected);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(connection, message);
    xpc_release(message);
    int result = -1;
    if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY && xpc_dictionary_get_bool(reply, "ok")) {
        size_t bytes = 0;
        const Frame *pcm = xpc_dictionary_get_data(reply, "pcm", &bytes);
        const uint64_t stamp = xpc_dictionary_get_uint64(reply, "stamp");
        result = 0;
        if (pcm && bytes <= Slice * sizeof(Frame) && bytes % (RealtimeFrames * sizeof(Frame)) == 0 && fresh(stamp, clockNS(), 65 * NSEC_PER_MSEC)) {
            memcpy(frames, pcm, bytes);
            result = (int)(bytes / sizeof(Frame));
        }
        *lost = xpc_dictionary_get_uint64(reply, "lost");
    }
    xpc_release(reply);
    return result;
}
