#include <cstdio>
#include "http/file_channel.h"
#include "http/http_auth.h"

static Http::AccessKey key;

static bool Authorized(std::string_view authorization)
{
    return key.accepts(authorization);
}

int main(int argc, char **argv)
{
    if (argc != 3 || key.init() != 0) return 1;
    Http::FileChannel channel;
    channel.start(argv[1], argv[2], Authorized);
    std::printf("%s\n", key.value().c_str());
    std::fflush(stdout);
    while (std::getchar() != EOF) {}
}