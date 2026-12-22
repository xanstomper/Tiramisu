# Version and branch status

`master` at commit `35c2c75` is **v0.2.27.0** plus two README-only commits
(`000baca`, `35c2c75`) after the `v0.2.27.0` tag. `package/AppxManifest.xml`
and the update-check fixtures in `tests/test_update_check.cpp` both carry
`0.2.27.0`.

This worktree is pinned to that `35c2c75` base. The remote `origin/master` tip
is `1324527` (`v0.2.54.0-41`), 329 commits ahead and includes later lane work;
it is not the base of this worktree.

Relative to the `35c2c75` base, the tags in the table below exist only on the
unmerged branches listed.

| Version | Where |
| --- | --- |
| `v0.2.27.0` | `master` at `35c2c75` (+ two README-only commits) |
| `v0.2.30.0`–`v0.2.54.0` | unmerged `feat/wine-msix-lane1`–`feat/wine-msix-lane10` branches |

Later tags in that range, including the latest `v0.2.54.0`, exist only on the
unmerged `feat/wine-msix-lane1` … `feat/wine-msix-lane10` branches. Those
branches are roughly 300 commits ahead of `master` and contain Wine
POSIX-to-MSIX export work, crash repairs, and release notes up to `v0.2.54.0`.
They have not been merged, so `master` is not the build for those tags and
`CHANGELOG.md` is not their release history.

When a lane is merged or rebased onto `master`, promote its release notes and
bump `package/AppxManifest.xml` (and the update fixtures) before cutting the
next tag.
