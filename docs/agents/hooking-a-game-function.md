# Task guide: hooking a game function

Use this when a change needs to run our code at a place in the game program, or needs to call one
of the game's own functions.

## Where things go

| What | Where |
|---|---|
| The address of the place | `port/arico/binding` only: a row in `data/CUSA03627.hooks.json` for a hook, a named constant in `game_functions.h`, `game_variables.h`, `game_constants.h` or `game_function_tables.h` for everything else |
| The layout of a record the game hands us | a header in `port/arico/binding`, with named fields |
| Reading and writing the game's memory | the helpers in `port/arico/binding/native_guest.h`; do not write your own |
| The code the hook runs | the folder the feature belongs in ([where a change belongs](architecture.md)), using the names from the binding |

## Adding a hook

1. Add a row to the hook table: a name in our own words, the address, the mode (`call` replaces
   the function, `mid` runs our code inside it, `replace` is a plain jump to our function for a small
   function the game calls very often; for `count`, `args` and `snap` look at rows that use them),
   the handler,
   and `expect`: the bytes that stand at that address in the unchanged game.
2. Write the handler in the feature's folder.
3. Run `python tools/migration/hook_table.py`, `guards.py` and `game_calls.py` from `port/` and
   read what changed. Write their baselines again only when the change is the one you meant.

## Naming a field

Outside `port/arico/binding`, `raw_offsets.py` refuses a plain number that says where something lies in
the game's memory. Name the field instead:

```cpp
const u64 swap = R<u64>(rd + 0x2d0);                              // refused
const u64 swap = R<u64>(rd + offsetof(RenderDevice, swap_chain)); // good
```

1. Find out which record the address points to. The same offset is another field in another record,
   so never go by the number alone.
2. Look for the record in `port/arico/binding` and use the field if it is there.
3. If not, add the field to the record's header, or make a header for a new record: only the fields
   the code uses, padding between them (`u8 unused_00c[0xa];`), and per field a
   `static_assert(offsetof(Record, field) == 0x18);`.
4. Keep reading and writing through `R` and `W`. Do not turn the address into a pointer to the struct.

The size of a record, or the step from one to the next, is `sizeof(Record)`, with a `static_assert` on
the size. `offsetof` and `sizeof` are unsigned 64-bit: in a 32-bit or signed sum, or in the arguments of
a call into the game, write `u32{offsetof(Record, field)}` where a `u32` is meant. A field we cannot
explain is named after what our code does with it; do not guess a meaning.

`python tools/migration/raw_offsets.py --list PART` shows every place it counts in the files with PART
in their name.

## Things that go wrong

- **The table is all or nothing.** If the bytes at one hook are not the expected ones, no hook
  goes in and the game restarts in a loop. Nothing else may change the bytes at a hook before the
  hooks are installed, and two hooks may not overlap.
- **A hook that replaces or skips game code also skips every fix that sat in that code.**
  `guards.py` lists which. Carry the fix over into our code, or the old bug returns.
- **Calling a game function with too few arguments compiles without a word** and then reads
  whatever is left in a register. `game_calls.py` keeps the argument counts; do not wave a
  difference through.
- **The game runs these places from several threads.** Say in the pull request which thread your
  handler runs on, if you know; ask if you do not.
- **Other discs.** The table is for update 01.03. The game refuses any other program at start.

## Names and notes

Name what the function does, in plain words. Do not put names, notes or code from a private
analysis of the game into the repository: no made-up tool names, no references to private notes.
A check refuses the common forms; the rule holds for the rest too
([what may not go into the repository](what-stays-out.md)).

## Prefer the game's own knobs

Before hooking, look whether the game already has a setting for it (many values are script or
data driven). One changed value beats a hook. And a fix that corrects our side of things is the
aim here; redesigning how the game itself works is out of scope for this project.
