# Contributing to WacOS

Thanks for wanting to help! Before you open a pull request, please read this.

## Who is listed as a contributor

The contributors list is for people who really build WacOS. You show up as a contributor once you have
**at least 10 merged commits with meaningful changes**: new features, real bug fixes, performance work.

Changes that don't count toward the 10:

- typo fixes, single strings, README or documentation tweaks;
- formatting, renames or comment-only changes;
- generated or bulk changes without real work behind them.

Until you reach 10 meaningful commits, your pull request may be rewritten and merged as a commit of mine, without
co-author credit. Contributors who fall below this bar may be removed from the history.

## Pull requests

- One topic per pull request, with a short description of what changed and how you tested it.
- New options start **off by default** unless they fix a bug.
- WacOS is written in C++: send changes to the code in `src/` (see Build in the README). The experimental Rust
  port in `rust-teste/` is not maintained and pull requests to it are closed.
- Build it with `build.cmd` and test it on your PC before opening the pull request.
- Don't add third-party code, icons, fonts or sounds without saying where they come from and under which license.
- By sending a pull request you agree that it is released under the WacOS license (see [LICENSE](LICENSE)).

## Bugs

Open an issue with your WacOS build (System Settings > General > About), your Windows version, your graphics card and
`%LOCALAPPDATA%\Programs\WacOS\bin\shell.log`. Issues without any information may be closed.
