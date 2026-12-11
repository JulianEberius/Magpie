#!/usr/bin/env python3
# Draws the menu bar icon: a magpie's head with an open beak next to a disc,
# as 18-point template SVGs. The disc is a ring when no source is connected
# and solid when one is. Run from the repository root; it rewrites the two
# SVGs in HostApp/Assets.xcassets.
def circle(cx, cy, r):
    return f"M{cx-r:.2f},{cy} a{r},{r} 0 1,0 {2*r},0 a{r},{r} 0 1,0 {-2*r},0 Z"
BUST = "M1.2,17.2 C0.9,11 1.6,2.3 7.1,2.3 C9.4,2.3 10.9,3.5 11.3,4.9 L17,2.4 L12.3,7.1 L15.8,8.5 L11.7,9.6 C11.3,11.2 10.1,12.2 9.3,13.3 C8.7,14.3 8.5,15.6 8.5,17.2 Z"
EYE = circle(8.3, 5.9, 1.3)
PUPIL = circle(8.55, 5.75, 0.55)
PATCH = "M2.3,14.2 C3.6,12.0 5.8,11.0 7.9,11.0 C6.4,12.0 4.4,13.4 2.7,15.8 Z"
disc = (13.1, 13.3, 4.4)
def svg(filled, size=18):
    if filled:
        d = f'<path fill-rule="evenodd" d="{circle(*disc)} {circle(disc[0], disc[1], 1.3)}" mask="url(#gap)"/>'
    else:
        d = (f'<path fill-rule="evenodd" d="{circle(*disc)} {circle(disc[0], disc[1], disc[2]-1.0)}" mask="url(#gap)"/>\n'
             f'  <path fill-rule="evenodd" d="{circle(disc[0], disc[1], 1.7)} {circle(disc[0], disc[1], 0.75)}" mask="url(#gap)"/>')
    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="{size}" height="{size}" viewBox="0 0 18 18">
  <defs>
    <mask id="gap" maskUnits="userSpaceOnUse" x="0" y="0" width="18" height="18">
      <rect width="18" height="18" fill="white"/>
      <path d="{BUST}" fill="black" stroke="black" stroke-width="1.8" stroke-linejoin="round"/>
    </mask>
  </defs>
  <path fill-rule="evenodd" d="{BUST} {EYE} {PATCH}"/>
  <path d="{PUPIL}"/>
  {d}
</svg>
'''
for name, filled in (("MenuIcon", False), ("MenuIconConnected", True)):
    open(f"HostApp/Assets.xcassets/{name}.imageset/{name}.svg", "w").write(svg(filled))
