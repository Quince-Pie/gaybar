#include "worker/channel.h"
#include "worker/child.h"

int main(int argc, char **argv)
{
    pid_t parent;
    return gb_child_parent(argc, argv, &parent) < 0 ? 70 : gb_worker_child(parent);
}
