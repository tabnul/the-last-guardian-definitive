# Contributing

Thanks for wanting to help. Fixes, features, translations, test reports and ideas are all welcome.
This page says how to get a change in. It is short on purpose; the details live in the task guides
it links to.

## Ways to help without writing code

- **Report a bug.** Use the launcher's **Report a problem on GitHub** button: it collects the log
  with user names removed, makes a zip in the logs folder and opens the issue form. Name the scene
  exactly (where in the game, what you did).
- **Test.** Other discs, other graphics cards, Linux and the Steam Deck are where we see least.
  A short "works / does not work on X" report with the log helps.
- **Translate.** The texts of the launcher and the in-game menu are in `port/launcher/lang/*.json`.
  Corrections to a language you speak are welcome.

## Before you start on code

- For anything bigger than a small fix, open an issue first and say what you plan. That saves you
  work if someone is already on it or the idea does not fit.
- Read [Where a change belongs](docs/agents/architecture.md). The code is split into folders with
  rules, and CI checks them.
- Read [What may not go into the repository](docs/agents/what-stays-out.md). In short: no game
  files, no game art, sound or text, no console SDK material, and no code copied from projects
  whose licence does not fit GPL-2.0. A pull request that contains any of it is closed.

## Making a pull request

1. Fork the repository and make a branch from `integration`. Pull requests go to `integration`;
   `master` only receives releases.
2. Keep one subject per pull request. A small pull request is looked at sooner.
3. Build and run the checks on your own machine first:
   [Build and check](docs/agents/build-and-check.md). GitHub runs the folder
   rules on the pull request, and the build and the tests after the merge.
4. Fill in the pull request form: what and why, what you tested (disc, system, graphics card,
   frame rate mode, scenes by name), and credits.
5. Someone looks at it. Expect questions; a change to the game's behaviour is usually tried in the
   game before it is merged.

What we look for:

- **The game stays as the makers meant it.** Fixes and options are welcome; changes to how the
  game plays are not, unless they are an option that is off by default.
- **A workaround is called a workaround.** If your change hides a problem instead of removing its
  cause, say so in the pull request. That is fine, but we want to know.
- **Settings reach every screen.** A new setting is in the launcher, the in-game menu and
  `tlg.ini`, with texts in every language pack:
  [Adding a setting or a switch](docs/agents/adding-a-setting.md).
- **Production code, not experiments.** What is merged is what players run. A change that helps
  comes in as the way the port works; one that is not proven yet stays in your fork; a choice for
  players is a real setting. No "old way / new way" switches and no test aids in a pull request.
- **English only** in code, comments, documents and commit messages. Other languages live in the
  language packs.
- **Credit others.** Code or ideas from someone else: name them (@login) and link the source.

More guides for jobs that come back often are in [docs/agents/](docs/agents/). They are written
for people and for coding agents alike.

## Coding with AI tools

Allowed. You answer for what you send in: read it, build it, test it, and say in the pull request
what you tested yourself. The rules above apply in the same way, above all the one on what stays
out of the repository.

## Licence

The project is GPL-2.0, see [port/LICENSE](port/LICENSE). By opening a pull request you agree that
your contribution is published under that licence.
