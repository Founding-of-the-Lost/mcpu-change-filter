# v38 floorplan experiment: keep the DDR3 subsystem's fabric logic (k7ddr_sub: LiteDRAM controller, PHY glue, SCN2,
# DDR side of the bridge) in a box beside its I/O (right edge, bottom two clock regions, SLICE rows 0..99).
# Runs as a pre-place script after clocks.py (exec'd from clocks_fp.py); does nothing at pre-route (cells placed).
# Cells lose their hierarchy names in synthesis, so membership is voted from the names of the nets they touch,
# then spread one round to anonymous neighbours. Env: FP_X0 FP_X1 FP_Y0 FP_Y1 (SLICE site coords), FP_OFF=1 disables.
import os, re, collections, json
if os.environ.get('FP_OFF') != '1' and any(it.second.bel is None for it in ctx.cells):
    X0, X1 = int(os.environ.get('FP_X0', 108)), int(os.environ.get('FP_X1', 153))
    Y0, Y1 = int(os.environ.get('FP_Y0', 0)), int(os.environ.get('FP_Y1', 112))
    site = re.compile(r'^SLICE_X(\d+)Y(\d+)/')
    ctx.createRectangularRegion('ddr_box', 0, 0, 0, 0)      # empty rectangle; real contents added bel by bel below
    nb = 0
    for b in ctx.getBels():
        m = site.match(str(b))
        if m and X0 <= int(m.group(1)) <= X1 and Y0 <= int(m.group(2)) <= Y1:
            ctx.addBelToRegion('ddr_box', b); nb += 1
    GLOBAL = 400                                              # nets this wide are resets/enables: don't vote with them
    def is_ddr(n): return n.startswith('k7ddr_sub.') or n.startswith('$flatten\\k7ddr_sub.')
    def movable(c): return c.bel is None and (str(c.type).startswith('SLICE') or str(c.type).startswith('CARRY') or 'F7' in str(c.type) or 'F8' in str(c.type) or 'RAM' in str(c.type) and 'RAMB' not in str(c.type))
    cells = {str(it.first): it.second for it in ctx.cells}
    def nets_of(c):
        for p in c.ports:
            n = p.second.net
            if n is not None and n.driver is not None and len(n.users) < GLOBAL: yield n
    member, unknown = set(), []
    for name, c in cells.items():
        if not movable(c): continue
        v = collections.Counter('d' if is_ddr(str(n.name)) else ('o' if not str(n.name).startswith('$') else 'a') for n in nets_of(c))
        if v['d'] > v['o']: member.add(name)
        elif v['o'] == 0: unknown.append(name)
    # one round: anonymous-only cells join if most of their neighbouring cells are members
    added = 0
    for name in unknown:
        cnt = collections.Counter()
        for n in nets_of(cells[name]):
            others = [str(n.driver.cell.name)] + [str(u.cell.name) for u in n.users]
            for o in others:
                if o != name: cnt['m' if o in member else 'x'] += 1
        if cnt['m'] > cnt['x']: member.add(name); added += 1
    for name in member: ctx.constrainCellToRegion(name, 'ddr_box')
    rep = {'box': [X0, X1, Y0, Y1], 'bels_in_box': nb, 'constrained_cells': len(member), 'via_neighbours': added}
    json.dump(rep, open('FLOORPLAN.json', 'w')); print('floorplan', rep)
