# treeland packaging source snapshot

Standalone build-ready snapshot of the Fedora DDE enhanced Treeland
compositor, used by the Gentoo DDE overlay and the Ubuntu `ubuntu-deepinde`
PPA.

- Source: https://github.com/Fedora-Remix-DDE/treeland-enhanced (commit 040517fd, 0.12.6 tree)
- Version: 0.12.6
- Base: linuxdeepin/treeland master 5cdc6ef0 (0.12.6)
- Overlay patches are merged: lock screen logo URL / empty password,
  gettimeofday capture fix, blur region rect cap, rounded undecorated
  windows, window effects + GXDE portal, window avoidance/slide planner and
  switches, version tagging, and the Qt 6.12 Waylib partial-redraw
  adaptation from the enhanced fork.
