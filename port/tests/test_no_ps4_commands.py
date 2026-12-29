"""The renderer writes no commands of the PS4's graphics card.

The game still has functions of its own that fill command buffers, but nothing reads those; our code has no business there. A command of that card starts with a
header word whose top bits are 11, and is written through the "next command" address of the game's graphics context, so both are looked for.

One header word is still read, not written: see READ."""
import pathlib
import re
import unittest

PORT = pathlib.Path(__file__).resolve().parent.parent
FOLDERS = ("arico", "platform", "ui", "app")
# of the lowest byte only two bits are in use: 0xc0d1a109 is some other number. The number may end in u, ul, ull, ...
HEADER_WORD = re.compile(r"\b0x[cC]0[0-9a-fA-F]{4}0[0-3](?=[uUlLzZ]*\b)")
NEXT_COMMAND = re.compile(r"\bcommand_cursor\b|\b0x47[dD]0\b")
# {file: words}, each with its reason
READ = {
    # The game's own code writes this note at the end of a frame's last command buffer. It says whether the flip also writes a label or raises the
    # end-of-frame interrupt, and that is said nowhere else: not in the arguments of the submit, and not at the two places our hooks sit in the game's
    # frame end. Only a new hook where the game picks the kind could replace the read.
    "arico/device/driver_rules.h": {"0xc03e1000"},
}
COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)


def breaches(text):
    code = COMMENT.sub("", text)
    return HEADER_WORD.findall(code) + NEXT_COMMAND.findall(code)


class NoPs4Commands(unittest.TestCase):
    def test_no_code_writes_a_command(self):
        found, read = [], []
        seen = 0
        for folder in FOLDERS:
            for path in sorted((PORT / folder).rglob("*")):
                if path.suffix not in (".cpp", ".h", ".inc"):
                    continue
                name = path.relative_to(PORT).as_posix()
                if name == "arico/binding/graphics_context.h":
                    continue  # the record that says where the field is
                seen += 1
                words = breaches(path.read_text(encoding="utf-8", errors="replace"))
                found += [f"{name}: {what}" for what in words if what not in READ.get(name, ())]
                read += [(name, what) for what in words if what in READ.get(name, ())]
        self.assertGreater(seen, 300)
        self.assertEqual(found, [])
        self.assertEqual(read, [(name, word) for name, words in READ.items() for word in words], "once each; take out of READ what is gone")

    def test_a_command_would_be_found(self):
        for number in ("0xC0012D00", "0xC0012D00u", "0xc0012d02U", "0xc0012d00ul", "0xC0012D00ULL"):
            self.assertTrue(breaches(f"*out++ = {number};"), number)
        self.assertFalse(breaches("put(param, 0xc0d1a109u);"))
        self.assertTrue(breaches("Wr<u32>(Rd<u64>(context, offsetof(GraphicsContext, command_cursor)), 1);"))
        self.assertFalse(breaches("// the game adds to its address at 0x47d0"))


if __name__ == "__main__":
    unittest.main()
