# Task guide: adding a setting or a switch

Use this when a change adds something a player can choose, or an environment switch for tests and
debugging.

## First: does it need a switch at all

This is production code, not a place for experiments: what is merged is what players run. A change
has three possible outcomes, and only the last one adds something anybody can set:

- **It helps.** It comes in and is simply how the port works. No switch beside it for the old way.
- **It does not help, or it is not proven yet.** It stays out, in your fork or branch, until it is.
- **A player should choose.** Then it is a feature: a real setting in the launcher and the in-game
  panel (see "A setting for players" below), not an environment switch.

So a pull request does not bring an "old way / new way" switch, a switch that is off by default
waiting for tests, or the test aids used to find a fault. Those stay in the fork. The port once
carried more than two hundred switches that nobody set; the list is short now and stays short.

## A switch (`TLG_...`)

1. Add its name to `port/arico/diag/switch_names.inc`.
2. Read it through `Core::Diag` (`port/arico/diag/switch_reader.h`), or in C and in `platform/`
   through `port/platform/switches.h`. Nothing else may read the environment.
3. Add its row to [port/docs/switches.md](../../port/docs/switches.md), in its section, sorted by
   name: values, default, kind (`player`, `test`, `debug`, `build`), what it does.
   `tests/test_switches_doc.py` fails when a switch has no row or a row has no switch.
4. A switch that turns a fix off is for finding a fault. It must not point at code that no longer
   exists, and it is not a second way to run the game.

## A setting for players

A setting is finished when all of these hold:

- It is in **every** place a player sets things: the launcher and the in-game menu (Insert, or
  R3 + L2), with the same choices and the same default.
- Its texts are in English in the code, and **every shipped language pack** has its lines
  ([port/docs/language-packs.md](../../port/docs/language-packs.md)). Check one other language in
  the running launcher, not only English.
- The default is the game's own behaviour unless there is a stated reason. Shipped presets carry
  the new setting too.
- As much as is sensible is adjustable, and the README's feature list mentions it if a player
  would look for it there.
- A saved value from an older version still loads.

## Before you add one

Look whether the setting already exists under another name, in the launcher, the menu or the
switch list. Extending an existing one beats adding a neighbour.
