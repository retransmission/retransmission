// Gives the swarm rig's daemon container an on-link IPv4 default route
// through one interface, as `ip route add default dev INTERFACE` would.
//
// The daemon image gives this program CAP_NET_ADMIN as a file capability, so
// the container needs no root user: it works only where the container's
// bounding set has CAP_NET_ADMIN, which run-swarm.sh adds for µTP runs.
//
// Usage: swarm-route INTERFACE

#include <net/route.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

int main(int argc, char** argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s INTERFACE\n", argv[0]);
        return 2;
    }

    // Destination and mask 0.0.0.0 with no gateway: every address is on the link.
    struct rtentry route;
    memset(&route, 0, sizeof(route));
    ((struct sockaddr_in*)&route.rt_dst)->sin_family = AF_INET;
    ((struct sockaddr_in*)&route.rt_genmask)->sin_family = AF_INET;
    route.rt_flags = RTF_UP;
    route.rt_dev = argv[1];

    int const fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || ioctl(fd, SIOCADDRT, &route) != 0) {
        perror("Adding the default route");
        return 1;
    }
    return 0;
}
