# Notes for contributors and coding agents

- This is production code, not a place for experiments: what is merged is what players run. A
  change that helps comes in as the way the port works. One that is not proven yet stays in your
  fork. A choice for players is a real setting. Do not add an "old way / new way" switch, a switch
  that is off waiting for tests, or a test aid; see
  [Adding a setting or a switch](docs/agents/adding-a-setting.md).
- Releases: the tag message has a fixed format that the launcher's update window reads. Follow
  [docs/releasing.md](docs/releasing.md) and run its check before tagging; CI refuses a release
  whose message breaks it.
- Task guides: step-by-step notes for jobs that come back often live in [docs/agents/](docs/agents/).
  They are plain pages for any coding agent or person; read the matching one before you start.
  - [Where a change belongs](docs/agents/architecture.md): the folders, their rules and the checks.
    Read this before any code change.
  - [Build and check](docs/agents/build-and-check.md): what must be green before a pull request.
  - [Pictures and sweeps](docs/agents/pictures-and-sweeps.md): one tool per job, old against new.
  - [Hooking a game function](docs/agents/hooking-a-game-function.md): the hook table and calls into
    the game.
  - [Adding a setting or a switch](docs/agents/adding-a-setting.md): registry, every screen, every
    language pack.
  - [What may not go into the repository](docs/agents/what-stays-out.md): game files, SDK material,
    other people's code.
  - [Scene check](docs/agents/scene-check.md): visit every start point of the game, measure each,
    compare two runs.
