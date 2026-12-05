"""File input and generation tooling, kept apart from the core analyzer.

The product measures live DeckLink input (core package `tools`). This
package is the offline workbench that preceded it, retained for work on
recordings: ffmpeg-based file reading, file analysis CLIs, the file-driven
GUI, and the synthetic test-file renderer.

Dependency direction is one-way: filemode imports the core; the core never
imports filemode.
"""
