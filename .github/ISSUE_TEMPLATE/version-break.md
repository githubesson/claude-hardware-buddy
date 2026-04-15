---
name: Claude Desktop version broke the patcher
about: The patcher used to work but stopped after a Claude Desktop update
title: "Patcher broke on Claude Desktop <version>"
labels: version-break
---

**Claude Desktop version**
(Right-click the `claude.exe` under WindowsApps → Properties → Details → File version. Or paste from the Help menu inside Claude.)

**Error message from the patcher**
```
(paste the full error, especially the "Gate-flag pattern not found" block)
```

**Bundle details (optional, helpful for fixing)**
If you're comfortable rummaging through the app:
1. Extract `app.asar` manually: `npx @electron/asar extract <path-to-app.asar> out/`
2. Open `out/.vite/build/index.js`
3. Search for `2358734848`
4. Paste the surrounding ~200 characters here (it's a minified bundle, so a long single line is expected)

**OS**
- [ ] Windows 10
- [ ] Windows 11
- [ ] Other: ___
