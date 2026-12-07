# Repository-local agent rules

## WebUI (single version)

- On 2026-11-02 the human established the former V2 as the only WebUI. It is
  maintained on `main` of the separate Dice-Next-WebUI repository and packaged
  directly as `web/dist`. The old V1 is archived, read-only, on `v1-webui`.
- Do not reintroduce a version switch, a dual bundle or V1 fallbacks. Old
  `/v1/` and `/v2/` URLs only redirect to the root (`service/webui_legacy.h`).
- WebUI behavior/API changes still need their translations, search entries,
  help, tests and docs updated together.

## Dice-Next-App API contract

- `server/api/app-contract.json` lists every endpoint, method and response
  field the native App (Dice-Next-App) relies on;
  `.github/scripts/test_app_contract.py` fails when a listed route, method or
  field disappears from the core. Do not delete entries to make it pass:
  keep the route working or change the App first, then edit the contract.
- Breaking the App on purpose also means raising `kMinClientApiLevel` in
  `server/src/common/version.h`; adding an endpoint the App needs means raising
  `kApiLevel`.

- Do not create a Git commit unless the user explicitly asks for one.
- When a commit is requested, use the repository's existing human-configured
  Git identity. Never set, replace, or inject an LLM/AI author or committer
  email, and never add AI `Co-authored-by` or similar attribution trailers.
- Stage and commit only the changes that belong to the user-authorized task.
  Preserve unrelated user work and never bundle opportunistic fixes.
- An inspection, diagnosis, or report request is read-only unless the user also
  asks for implementation. Report unrelated findings instead of fixing them.
- Do not push, publish, open a pull request, or otherwise modify a remote unless
  the user explicitly requests that remote action.
- Use `Fixes #N` only for an issue that the committed code actually resolves and
  that has been verified in proportion to its risk.
- For an authorized feature/fix commit, write a concise Chinese subject. A large
  change may add an optional `Release-Notes:` block of user-facing bullets,
  terminated by `End-Release-Notes`. Prefix bullets with `feat:`, `fix:`, `perf:`
  or `breaking:` when they need a category different from the commit subject.
  Keep test logs, internal prompts and attribution/email trailers out of this
  block. Without it, CI uses the subject; routine build-counter/CI/docs commits
  stay in the collapsed full history instead of the feature summary.
