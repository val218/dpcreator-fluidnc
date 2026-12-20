# R3 firmware (dpCORE): rules for every Claude session

## dpCREATOR coordination (mandatory)

This component is one of several dpCREATOR parts built in separate conversations (R3 firmware,
SmartTabUI pendant, WebUI, Uploader, IO16, Link, OS). Conversations cannot see each other. They
coordinate **only** through the repo **val218/dpCREATOR-contracts**. Your component name there is
**`r3`**.

**Before any change**
1. Attach and pull val218/dpCREATOR-contracts. Read its README.md, your row in REGISTRY.md,
   `inbox/r3.md` and the contracts listed for you.
2. Do the open tickets in `inbox/r3.md` first, or tell the user why not.

**A change that another component sees** (console command, `[MSG:...]` line, realtime byte, HTTP
route, JSON field, UART frame, file format or path, hostname, R3 API level) is not done until, in
the same session:
- the contract in `contracts/` is updated (a new R3 API level is reserved in REGISTRY.md and pushed
  **before** the code is written);
- a ticket is filed in the inbox of every component that has to react;
- one line is added to CHANGELOG.md;
- the contracts repo is pushed.

Never edit another component's repo: file a ticket in its inbox. Never keep a copy of a contract in
this repo: link to the contracts repo.

**At the end of every session**
1. Mark the tickets you finished `done (<commit> on <branch>)` and move them under **Done**.
2. Update your row in REGISTRY.md (working branch, version, API level).
3. Report to the user in a short block:
   - **Changed:** what changed, commits and branch
   - **Contracts:** which contract files changed, or "none"
   - **Tickets filed:** `inbox/<component>` and ticket id, or "none"
   - **Tickets closed:** ids
   - **Still open:** anything unfinished or unsure
