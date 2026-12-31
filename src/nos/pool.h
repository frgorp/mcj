#pragma once

namespace nos {
// Explicit foreground server and one-request AF_UNIX client. Neither
// checkpoint nor single-shot restore enters the pool implicitly.
int pool_main(int argc, char** argv);
} // namespace nos
