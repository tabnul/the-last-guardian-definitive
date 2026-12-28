# Releasing

A release is published by pushing an annotated tag named `vX.Y.Z-release`. CI builds Windows and
Linux and publishes the release. The release text is the tag message followed by
`.github/release-template.md` (Download, What you need).

## Tag message format

The launcher's update window ("What's new") lists the changes of every release since the
player's version. It reads them from the tag message, so the message must follow this format.
CI checks it twice: once at the start of the build, and once before publishing. A message that
breaks a rule stops the release.

```markdown
v0.21.0

- **One-click update in the launcher** (#162). The launcher downloads, checks and installs a new
  version, then restarts. Your settings and saves stay.
- **Boy no longer falls through the floor in the tower** (#170). In s17_SentinelTower
  `ST_010_BrainRoom` the boy could drop through the floor after a load.
- **Small fixes:**
  - The Sharpening box works on the first click (#150).
  - A memory leak in the command reader is fixed.

Thanks @someone for the report and @someone-else for the fix.

Shaders are built once more on the first start.
```

Rules:

- One line per change: `- **Headline** (#N). Details.` The window shows only the bold
  headline and the issue numbers, so the headline must make sense on its own. The issue numbers
  are optional; several are written `(#1, #2)`.
- Every change starts with a bold headline. A plain `- Some sentence.` line is refused.
- Never put two changes on one line. Start each `- **...**` on its own line.
- Small items go under one `- **Small fixes:**` line, as indented `  - ` items. These items may
  be plain text.
- Thanks, notes about shaders and other text go below the list, as plain paragraphs (not
  bullets).
- Do not add `## ` headings to the tag message: the template adds Download and What you need.

Optional, for the update window:

- `> [!IMPORTANT]` (also NOTE, TIP, WARNING, CAUTION) block: shown as a banner above the list.
- `<!-- launcher: manual-install -->` anywhere in the message: the window shows no Install
  button for this release (for releases that need a manual step).

## Check before tagging

Write the message to a file and run:

```sh
python3 port/launcher/release_notes.py --check notes.md
```

No output means it is fine. Then tag and push:

```sh
git tag -a v0.21.0-release -F notes.md
git push origin v0.21.0-release
```

Use `-F` (from a file), not `-m`, so the lines stay as written.
