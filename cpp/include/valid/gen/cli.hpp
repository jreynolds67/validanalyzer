// `valid generate` command line (spec 15).
#pragma once

namespace valid::gen {

// argv holds the arguments after "generate". Returns a process exit code.
int cli_main(int argc, char** argv);

}  // namespace valid::gen
