# Task guide: what may not go into the repository

These are the house rules of this project. They are not legal advice. When in doubt, leave it out
and ask.

## Never in a commit, an issue, a pull request or a release

- **Game files, whole or in part:** the game program, archives, textures, models, sound, music,
  video, text, fonts. Players bring their own copy ([game files](../game-files.md)).
- **Anything made from game files:** dumps of memory or shaders, recorded frames, pictures made
  from recordings, extracted or upscaled art, converted audio. A texture pack is built on the
  player's PC from the player's own files; we ship the recipe, never the result.
- **Console SDK material:** headers, libraries, documentation, sample code, firmware, keys.
- **Decompiled game code,** and names, notes or listings from a private analysis of the game. In
  the code we describe what a function does in our own words and keep only its address and the
  bytes we expect there.
- **Private data:** names, e-mail addresses, local paths with a user name, logs that carry them.

Screenshots of the running game, to show a bug or a feature, are fine in issues and release notes.

## Code from other projects

- The project is GPL-2.0 ([port/LICENSE](../../port/LICENSE)). Before you take code from somewhere
  else, check that its licence allows it. Code under GPL-3.0 only, or with no licence at all, does
  not come in; take the idea and write our own.
- Credit the author: by @login in the commit message, and in the README's credits with a thank
  you. This also holds for an idea or a method we rebuilt ourselves.
- Do not paste code whose origin you cannot name.

## Third-party libraries

- A library may be shipped only when its licence allows redistribution, and then unmodified and
  with its licence file. The README's credits list what is shipped and under which terms.
- A library we may not ship is fetched by the player or by a script on the player's PC
  (`port/tools/fetch_*.sh`).
- A new library: say in the pull request what its licence is and how it reaches the player.

## Words

- No statement that this project is official or endorsed by the game's publisher or the console
  maker. Trademarks belong to their owners.
- Nothing that helps to get the game without owning it: no links, no keys, no instructions.
