# Contributing to slang-ams

slang-ams adds Verilog-AMS to slang; everything else is upstream slang. If a problem shows up
with plain SystemVerilog, check it against [slang](https://github.com/MikePopoloski/slang)
and report it there.

For anything to do with Verilog-AMS, open an issue here with a small piece of code that shows
the problem. Say which section of the LRM (Accellera VAMS-2023) you're going by; the section
number is enough, and please don't paste text from the standard itself.

Changes need unit tests in `tests/unittests/vams/` and follow the same conventions as slang,
so read its [Developer Guide](https://sv-lang.com/developer-guide.html) first and run
`pre-commit` before you commit.
