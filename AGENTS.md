## Cleanup

Create temporary worktrees outside `~/projects`. Prefix everything a task creates (worktrees, build directories, containers, `systemd-run --user` units, background processes) with its issue or PR number, such as `mm-25-*`. Put large build output under `~/.cache/`, because `/tmp` is a RAM-backed tmpfs. When the task merges, hands off, or stops, first push unfinished changes as a branch or patch, then tear all of it down. Teardown is done when `git worktree list`, `docker ps -a`, `systemctl --user list-units --all` and `/tmp` show nothing from the task, except resources an active owner still uses. Name those resources and their owners in the hand-off.

## Agent skills

### Issue tracker

Issues and specs are tracked in GitHub Issues (`bmeares/MicroMeerschaum`) via the `gh` CLI. See `docs/agents/issue-tracker.md`.

### Triage labels

Default five-label triage vocabulary (`needs-triage`, `needs-info`, `ready-for-agent`, `ready-for-human`, `wontfix`). See `docs/agents/triage-labels.md`.

### Domain docs

Single-context layout (`GLOSSARY.md` and `docs/adr/` at the repo root). See `docs/agents/domain.md`.
