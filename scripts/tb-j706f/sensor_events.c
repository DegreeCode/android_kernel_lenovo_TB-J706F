// SPDX-License-Identifier: GPL-2.0-only
// Android API 29+, run as the Android shell. Five counts, in the order below.
#include <android/sensor.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>

static const int types[] = {
    ASENSOR_TYPE_ACCELEROMETER, ASENSOR_TYPE_GYROSCOPE,
    ASENSOR_TYPE_MAGNETIC_FIELD, ASENSOR_TYPE_LIGHT, ASENSOR_TYPE_PROXIMITY
};
enum { N = sizeof(types) / sizeof(types[0]), QUEUE = 1 };
static volatile sig_atomic_t stopped;

static void stop(int signo)
{
    (void)signo;
    stopped = 1;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(void)
{
    const ASensor *enabled[N] = {0};
    unsigned counts[N] = {0};
    int error = 0, registered = 0;
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    signal(SIGHUP, stop);

    ALooper *loop = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ASensorManager *manager = ASensorManager_getInstanceForPackage("com.android.shell");
    if (!loop || !manager)
        return 2;
    ASensorEventQueue *q = ASensorManager_createEventQueue(manager, loop, QUEUE, NULL, NULL);
    if (!q)
        return 2;

    for (int i = 0; i < N && !stopped; ++i) {
        const ASensor *s = ASensorManager_getDefaultSensor(manager, types[i]);
        if (!s)
            continue;
        int delay = ASensor_getMinDelay(s);
        if (ASensorEventQueue_registerSensor(q, s, delay > 100000 ? delay : 100000, 0) < 0) {
            error = 1;
            continue;
        }
        enabled[i] = s;
        ++registered;
    }

    int64_t start = now_ms();
    while (registered && !stopped) {
        int64_t now = now_ms();
        if (start < 0 || now < 0) {
            error = 1;
            break;
        }
        if (now - start >= 5000)
            break;
        int id = ALooper_pollOnce(100, NULL, NULL, NULL);
        if (id == ALOOPER_POLL_ERROR) {
            error = 1;
            break;
        }
        if (id != QUEUE)
            continue;
        ASensorEvent events[32];
        ssize_t n = ASensorEventQueue_getEvents(q, events, 32);
        if (n < 0 && n != -EAGAIN) {
            error = 1;
            break;
        }
        for (ssize_t j = 0; j < n; ++j)
            for (int i = 0; i < N; ++i)
                if (enabled[i] && events[j].type == types[i] &&
                    events[j].sensor == ASensor_getHandle(enabled[i]))
                    ++counts[i];
    }

    int missing = 0;
    for (int i = 0; i < N; ++i) {
        if (enabled[i] && ASensorEventQueue_disableSensor(q, enabled[i]) < 0)
            error = 1;
        if (!counts[i])
            missing = 1;
    }
    if (ASensorManager_destroyEventQueue(manager, q) < 0)
        error = 1;
    printf("%u %u %u %u %u\n", counts[0], counts[1], counts[2], counts[3], counts[4]);
    return (error || stopped) ? 2 : missing;
}
