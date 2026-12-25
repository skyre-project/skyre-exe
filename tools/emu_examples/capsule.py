# a capsule and a sphere: far, near, touching, and a radius that is not a number
def build(emu):
    def args(c):
        r = c.rng; o = c.obj; me, shape, point, matrix, out = o(1), o(2), o(3), o(4), o(5); f = c.m.wf; c.m.wq(me + 0x10, shape); nan = r.random() < .3
        for i in range(3): f(shape + 0x30 + 4 * i, r.uniform(-1, 1)); f(shape + 0x40 + 4 * i, r.uniform(-1, 1)); f(point + 4 * i, r.uniform(-1, 1))
        f(shape + 0x20, float("nan") if nan else r.uniform(.1, 1)); f(point + 12, .1); [f(matrix + 16 * a + 4 * b, float(a == b)) for a in range(4) for b in range(4)]; [f(out + 4 * i, 5.0) for i in range(8)]
        return [me, point, matrix, out]
    def closest(c, p, a, b, res): [c.m.wf(res + 4 * i, c.rng.uniform(-.5, .5)) for i in range(4)]
    return {0x141088ce0: dict(args=args, sigs={0x140c01ac0: ("void", [8, 8, 8, 8])}, models={0x140c01ac0: closest})}
