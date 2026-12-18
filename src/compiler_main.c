#include "compiler/compiler.h"
#include "worker/channel.h"

int main(int argc, char **argv)
{
    pid_t parent;
    return gb_child_parent(argc, argv, &parent) < 0 ? 70 : gb_compiler_child(parent);
}
