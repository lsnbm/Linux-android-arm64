#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include "http/file_stream.h"

int main()
{
    char pattern[] = "/tmp/ls-file-stream-XXXXXX";
    const char *created = mkdtemp(pattern);
    assert(created);
    const std::filesystem::path directory(created);
    const auto path = (directory / "binary file.bin").string();
    const std::string id(32, 'a');
    const std::string block(Http::FileStream::ChunkSize, '\xff');
    {
        Http::FileStream output;
        assert(output.open(path, true, id, false, true, block.size() * 70 + 1) == 0);
        for (int index = 0; index < 70; ++index) assert(output.write(block) == 0);
        assert(output.write(std::string(1, '\0')) == 0);
        assert(!std::filesystem::exists(path));
        assert(output.finish() == 0);
    }
    {
        Http::FileStream input;
        assert(input.open(path, false, id) == 0);
        assert(input.size() == block.size() * 70 + 1);
        std::string actual;
        for (int index = 0; index < 70; ++index)
        {
            assert(input.read(actual) == 0);
            assert(actual == block);
        }
        assert(input.read(actual) == 0 && actual == std::string(1, '\0'));
        assert(input.read(actual) == 0 && actual.empty());
    }
    {
        Http::FileStream refused;
        assert(refused.open(path, true, id) == -EEXIST);
    }
    {
        Http::FileStream interrupted;
        assert(interrupted.open(path, true, id, true, true, 10) == 0);
        assert(interrupted.write("partial") == 0);
        assert(interrupted.finish() == -EINVAL);
    }
    assert(std::filesystem::file_size(path) == block.size() * 70 + 1);
    assert(!std::filesystem::exists(directory / (".ls-upload-" + id + ".part")));
    {
        Http::FileStream empty;
        assert(empty.open(path, true, id, true, true, 0) == 0);
        assert(empty.finish() == 0);
    }
    assert(std::filesystem::file_size(path) == 0);
    {
        Http::FileStream refused;
        assert(refused.open("/dev/null", false, id) == -EINVAL);
    }
    std::filesystem::remove_all(directory);
    std::cout << "Binary stream >16MiB, empty file, overwrite and interrupted upload: PASS\n";
}