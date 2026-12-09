# pv_warp.py <dir> <w> <h>: checks a menu image's motion vectors (exec.c pv_resolve, LARECOMP_PV_CHECK=<frame> dumps
# build/pv_chk<0|1>_{color,mvcam,mv}_<w>x<h>.bin and pv_chk<0|1>_jitter.txt). Frame 0's colour is warped onto frame 1's
# by frame 1's motion - none, the camera x model's alone (mvcam), and with the draws' own motion (mv, objmv_replay_pv) -
# sampled bilinearly, with the two frames' jitter taken out, and the mean colour error on the image's drawn pixels
# (alpha > 0) printed: the right motion gives the lowest. Scaling the own motion by 0.5 / 2 / -1 should only make it
# worse (its size and direction are right).
import sys
import numpy as np

d, W, H = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])


def img(n):
    return np.fromfile(f"{d}/pv_chk{n}_color_{W}x{H}.bin", np.uint8).reshape(H, W, 4).astype(np.float32)


def mv(n):
    return np.fromfile(f"{d}/pv_chk1_{n}_{W}x{H}.bin", np.float16).reshape(H, W, 2).astype(np.float32)


def jit(n):
    try:
        return np.array([float(v) for v in open(f"{d}/pv_chk{n}_jitter.txt").read().split()[:2]], np.float32)
    except OSError:
        return np.zeros(2, np.float32)


c0, c1 = img(0), img(1)
cam, obj = mv("mvcam"), mv("mv")
dj = jit(0) - jit(1)  # (frame k's picture is the unjittered one moved by its jitter: c1(p) = c0(p + motion + j0 - j1))
yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
drawn = c1[..., 3] > 0
own = np.hypot(*(obj - cam).transpose(2, 0, 1))
moving = drawn & (own > 0.25)
print(f"drawn pixels {drawn.sum()}, own motion over 0.25 px {moving.sum()}, max own {own.max():.2f} px, "
      f"max camera x model {np.hypot(*cam.transpose(2, 0, 1)).max():.2f} px, jitter 0 {jit(0)} 1 {jit(1)}")


def err(m, ysign):
    x = np.clip(xx + m[..., 0] + dj[0], 0, W - 1.001)
    y = np.clip(yy + m[..., 1] + ysign * dj[1], 0, H - 1.001)
    x0, y0 = np.floor(x).astype(int), np.floor(y).astype(int)
    fx, fy = (x - x0)[..., None], (y - y0)[..., None]
    s = (c0[y0, x0] * (1 - fx) * (1 - fy) + c0[y0, x0 + 1] * fx * (1 - fy) +
         c0[y0 + 1, x0] * (1 - fx) * fy + c0[y0 + 1, x0 + 1] * fx * fy)
    return np.abs(s - c1).mean(axis=2)


# the jitter's vertical sign: the one that matches the still pixels best
still = drawn & (own <= 0.05) & (np.hypot(*cam.transpose(2, 0, 1)) <= 0.05)
ys = min((1, -1), key=lambda s: err(cam, s)[still].mean() if still.any() else 0)


def show(e):
    return f"{e[moving].mean():6.2f}" if moving.any() else "     -"


for name, m in (("none", cam * 0), ("camera x model", cam), ("with own motion", obj)):
    e = err(m, ys)
    print(f"{name:16s}: drawn {e[drawn].mean():6.2f} | moving {show(e)}")
for k in (0.5, 2.0, -1.0):
    print(f"own motion x{k:<4}: moving {show(err(cam + k * (obj - cam), ys))}")
