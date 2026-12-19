#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the diagnostic renderer and its slot parser with synthetic contacts only."""
from pathlib import Path
import argparse
import os
import struct
import subprocess
import tempfile
import zlib

ap = argparse.ArgumentParser()
ap.add_argument('work', type=Path)
ap.add_argument('--preview', action='store_true')
args = ap.parse_args()
args.work.mkdir(parents=True, exist_ok=True)
here = Path(__file__).resolve().parent
source = (here/'screen.h').read_text()
events = source[source.index('static void touch_event('):source.index('static int collect(')]
prefix = r"""
#include <linux/input.h>
#include <assert.h>
#include <stdio.h>
#include <limits.h>
#include "screen-ui.h"
"""
body = r"""
static void ev(struct survey *s, int type, int code, int value)
{
    struct input_event e = {.type=type, .code=code, .value=value};
    touch_event(s, &e);
}

static void contact(struct survey *s, int slot, int x, int y)
{
    ev(s, EV_ABS, ABS_MT_SLOT, slot);
    ev(s, EV_ABS, ABS_MT_TRACKING_ID, slot + 1);
    ev(s, EV_ABS, ABS_MT_POSITION_X, x);
    ev(s, EV_ABS, ABS_MT_POSITION_Y, y);
}

static void sync_frame(struct survey *s) { ev(s, EV_SYN, SYN_REPORT, 0); }
static void lift(struct survey *s) { ev(s, EV_ABS, ABS_MT_TRACKING_ID, -1); }
#define PITCH (WIDTH+11)
static unsigned int data[PITCH*(HEIGHT+2)];

static void draw(struct survey *s, int input, int time, const char *path)
{
    struct surface f = { .pixels=data+PITCH, .pitch=PITCH };
    for (int i=0; i<PITCH*(HEIGHT+2); i++) data[i]=0xdeadbeef;
    paint(&f,s,input,time);
    for (int x=0; x<PITCH; x++) {
        assert(data[x]==0xdeadbeef && data[(HEIGHT+1)*PITCH+x]==0xdeadbeef);
    }
    for (int y=0; y<HEIGHT; y++) {
        for (int x=WIDTH; x<PITCH; x++) assert(f.pixels[y*PITCH+x]==0xdeadbeef);
    }
    if (path) {
        FILE *out=fopen(path,"wb");
        assert(out);
        for (int y=0; y<HEIGHT; y++)
            assert(fwrite(f.pixels+y*PITCH,4,WIDTH,out)==WIDTH);
        assert(!fclose(out));
    }
}

int main(int argc, char **argv)
{
    struct survey s={};
    draw(&s,0,15,NULL);
    draw(&s,1,50,argc>1 ? "start.raw" : NULL);
    for (int i=-64; i<128; i++) {
        if (i>=0 && i<CONTACTS) continue;
        contact(&s,i,206,206);
        sync_frame(&s);
        assert(!s.seen && !s.hits && !s.multi);
    }
    contact(&s,0,1280,800);
    ev(&s,EV_SYN,SYN_DROPPED,0);
    contact(&s,1,1280,800);
    sync_frame(&s);
    assert(!s.seen && !s.hits);
    for (int i=0; i<5; i++) {
        contact(&s,0,targets[i].x,targets[i].y);
        assert(s.hits==((1U<<i)-1));
        sync_frame(&s);
        assert(s.hits==((2U<<i)-1) && !s.multi && s.seen);
        lift(&s);
        sync_frame(&s);
        if (i==2) draw(&s,1,35,argc>1 ? "mid.raw" : NULL);
    }
    assert(s.hits==ALL_TARGETS && !s.multi);
    contact(&s,7,0,0);
    sync_frame(&s);
    assert(!s.multi);
    contact(&s,2,WIDTH,HEIGHT);
    sync_frame(&s);
    assert(s.multi && s.points[2].x==WIDTH-1 && s.points[2].y==HEIGHT-1);
    for (int i=0;i<CONTACTS;i++) contact(&s,i,i%2?INT_MIN:INT_MAX,i%3?HEIGHT:0);
    sync_frame(&s);
    draw(&s,1,3,NULL);
    for (int i=0;i<CONTACTS;i++) {
        ev(&s,EV_ABS,ABS_MT_SLOT,i);
        lift(&s);
    }
    sync_frame(&s);
    draw(&s,1,0,argc>1 ? "passed.raw" : NULL);
    puts("PASS screen pattern, row padding, five targets, ten contacts, dropped frame and invalid slots");
    return 0;
}
"""


def preview(source, target):
    # Export a smaller sample of a host-rendered test pattern, never a device frame.
    def chunk(ident, data):
        return struct.pack('>I', len(data)) + ident + data + struct.pack('>I', zlib.crc32(ident+data))
    rgba = source.read_bytes()
    rows = bytearray()
    for y in range(0, 1600, 2):
        rows.append(0)
        for x in range(0, 2560, 2):
            pos = (y*2560 + x)*4
            rows.extend(rgba[pos:pos+3][::-1])
    header = struct.pack('>2I5B', 1280, 800, 8, 2, 0, 0, 0)
    target.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) +
                       chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))


with tempfile.TemporaryDirectory(dir=args.work) as tmp:
    path = Path(tmp).resolve()
    exe = path/'test'
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-O1', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-fno-pie', '-no-pie', '-I'+str(here),
                    '-x', 'c', '-', '-o', exe], input=prefix+events+body, text=True, check=True,
                   env=dict(os.environ, TMPDIR=str(path)))
    subprocess.run([exe] + (['preview'] if args.preview else []), cwd=path, check=True)
    if args.preview:
        for stage in ('start', 'mid', 'passed'):
            preview(path/(stage+'.raw'), args.work/(stage+'.png'))
