#include <echo/shell-ui/module.hpp>

#include <cstdio>

// The Wave-0 whole-program link: every module in contracts/layers.txt is reachable from shell-ui, so
// this executable failing to link means the declared graph and the code disagree.
int main() {
    std::printf("%s\n", echo::modules::shell_ui());
    return 0;
}
