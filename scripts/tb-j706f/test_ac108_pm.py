# SPDX-License-Identifier: GPL-2.0-only
"""Exercise Pearl microphone route and system sleep transitions on the host."""
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
import unittest


DRIVER = Path(__file__).resolve().parents[2] / "sound/soc/codecs/ac108.c"


def function(source, name):
    start = re.search(rf"^(?:static )?(?:int|void) {name}\(", source, re.M).start()
    return source[start:source.index("\n}", start) + 2]


STUBS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
typedef unsigned char u8;
#define BIT(n) (1UL << (n))
#define GENMASK(hi, lo) ((BIT((hi) + 1) - 1) & ~(BIT(lo) - 1))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define mutex_lock(lock) assert(!locked++)
#define mutex_unlock(lock) assert(!--locked)
#define dev_get_drvdata(d) (&adc)
#define i2c_get_clientdata(c) (&adc)
#define dev_err(...)
#define dev_err_ratelimited(...)
#define schedule_delayed_work(w, delay) (retries++)
#define regulator_disable_deferred(r, delay) assert(0)
#define msleep(n) assert(n == 20 && locked)
struct delayed_work { int unused; };
struct i2c_client { int unused; } client, *i2c_clt[] = { &client };
struct device { int unused; } dev;
struct regulator { int votes; };
"""

FAKES = r"""
static struct regulator rails[AC108_NUM_RAILS];
static struct ac108_priv adc = { .i2c = &client };
static int locked, retries, starts, resets, votes, error;
static struct regulator *stuck;

static int regulator_enable(struct regulator *r)
{
    assert(locked && r->votes == 1);
    ++votes;
    ++r->votes;
    return 0;
}
static int regulator_disable(struct regulator *r)
{
    assert(locked && r->votes == 2);
    if (r == stuck)
        return -EBUSY;
    if (r == &rails[AC108_L11])
        assert(rails[AC108_L17].votes == 1);
    --r->votes;
    return 0;
}
static int ac108_hw_init(struct i2c_client *client, const char *source)
{
    assert(locked && !adc.suspended && adc.enabled == AC108_ALL_RAILS);
    adc.initialized = !error;
    ++starts;
    return error;
}
static int ac108_reset(struct ac108_priv *a, struct ac108_result *result)
{
    assert(locked && !adc.suspended && adc.enabled == AC108_ALL_RAILS);
    adc.initialized = false;
    ++resets;
    return 0;
}
"""

CASES = r"""
int main(void)
{
    /* A successful probe is not an AC108 EN vote. */
    for (int i = 0; i < AC108_NUM_RAILS; i++) {
        rails[i].votes = 2; /* Another user's vote must always survive. */
        adc.supplies[i] = &rails[i];
    }
    adc.initialized = true;
    adc.enabled = AC108_ALL_RAILS;
    for (int i = 0; i < 10; i++) {
        assert(!ac108_i2c_suspend(&dev) && adc.suspended && !adc.enabled);
        assert(!ac108_i2c_resume(&dev) && !adc.suspended && !adc.enabled);
    }
    assert(!starts && resets == 1 && !votes);

    ac108_start();
    assert(adc.initialized && starts == 1);
    assert(!ac108_i2c_suspend(&dev));
    assert(!ac108_i2c_resume(&dev) && starts == 2 && adc.initialized);
    assert(!ac108_i2c_resume(&dev) && starts == 2);
    ac108_stop();
    assert(!ac108_i2c_suspend(&dev));
    assert(!ac108_i2c_resume(&dev) && starts == 2 && !adc.enabled);

    /* Last mixer write wins even across a suspended interval. */
    assert(!ac108_i2c_suspend(&dev));
    ac108_start();
    assert(!adc.enabled && starts == 2);
    assert(!ac108_i2c_resume(&dev) && starts == 3);
    assert(!ac108_i2c_suspend(&dev));
    ac108_stop();
    assert(!ac108_i2c_resume(&dev) && starts == 3 && !adc.enabled);

    /* A failed init unwinds even when a parent must wait for its child. */
    error = -EIO;
    stuck = &rails[AC108_L17];
    ac108_start();
    assert(starts == 4 && retries == 1 && !adc.initialized);
    assert(adc.pending_release == (BIT(AC108_L17) | BIT(AC108_L11)));
    assert(ac108_i2c_suspend(&dev) == -EBUSY && !adc.suspended);
    stuck = NULL;
    error = 0;
    assert(!ac108_i2c_suspend(&dev) && !adc.pending_release);
    assert(!ac108_i2c_resume(&dev) && starts == 5 && adc.initialized);

    /* A failed suspend restores a requested route before returning. */
    stuck = &rails[AC108_L11];
    assert(ac108_i2c_suspend(&dev) == -EBUSY && !adc.suspended);
    assert(starts == 6 && adc.initialized && adc.enabled == AC108_ALL_RAILS);
    stuck = NULL;
    ac108_stop();
    assert(!ac108_i2c_suspend(&dev));
    assert(!ac108_i2c_resume(&dev) && starts == 6);
    for (int i = 0; i < AC108_NUM_RAILS; i++)
        assert(rails[i].votes == 1);
    assert(!locked);
    return 0;
}
"""


class Ac108Power(unittest.TestCase):
    def test_mixer_requests_across_sleep(self):
        source = DRIVER.read_text()
        types = source[source.index("enum ac108_rail {"):
                       source.index("static const struct regmap_config")]
        methods = ("ac108_set_rail", "ac108_unwind", "ac108_enable_rails",
                   "ac108_power_up", "ac108_start", "ac108_stop",
                   "ac108_i2c_suspend", "ac108_i2c_resume")
        code = "\n".join([STUBS, types, FAKES, *(function(source, name) for name in methods), CASES])
        with TemporaryDirectory() as tmp:
            exe = Path(tmp) / "mic-pm"
            subprocess.run(["cc", "-std=c11", "-Werror", "-x", "c", "-", "-o", exe],
                           check=True, input=code, text=True)
            subprocess.run([exe], check=True)
