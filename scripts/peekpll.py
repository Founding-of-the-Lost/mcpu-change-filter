import json
j = json.load(open('/opt/mcpu-v38/src/artifacts/endpoint-hybrid-mapped.json'))
cs = j['modules']['mcpu_pcie_endpoint']['cells']
pll = [c for c in cs.values() if c['type'] == 'PLLE2_ADV'][0]
for p in ('CLKOUT0', 'CLKOUT1', 'CLKOUT2', 'CLKOUT3', 'CLKFBOUT'):
    b = pll['connections'].get(p)
    users = [(n, c['type'], q) for n, c in cs.items() for q, v in c['connections'].items() if b and b[0] in v and c['port_directions'].get(q) == 'input']
    print(p, b, users[:4], len(users))
bufs = [(n, c['connections']['I'], c['connections']['O']) for n, c in cs.items() if c['type'] == 'BUFG' and n.startswith('k7ddr_sub')]
print(bufs)
