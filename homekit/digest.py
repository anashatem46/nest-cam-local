"""Use the retained Digest test harness with socket calls simulated for UDP."""
import os
from pathlib import Path
import sys

sys.path.insert(0, os.environ.get("NEST_DIGEST_TEST_DIR", str(Path(__file__).resolve().parent.parent / "tests")))
import test_digest as suite

suite.HARNESS = suite.HARNESS.replace("#define send capture_send",r"""
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
static unsigned port;
static int fake_bind(const struct sockaddr *a) {
    port=ntohs(((const struct sockaddr_in *)a)->sin_port);
    if (!port) port=30000;
    return 0;
}
static int fake_addr(struct sockaddr *a,unsigned p) {
    *(struct sockaddr_in *)a=(struct sockaddr_in){
        .sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK),.sin_port=htons(p)};
    return 0;
}
#define socket(d,t,p) (50)
#define bind(fd,a,n) fake_bind(a)
#define getsockname(fd,a,n) fake_addr(a,port)
#define getpeername(fd,a,n) fake_addr(a,9)
#define connect(fd,a,n) (0)
#define close(fd) ((void)(fd))
#define send capture_send
""")
suite.main()
