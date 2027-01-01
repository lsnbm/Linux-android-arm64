#include <cassert>
#include <iostream>
#include "http/http_auth.h"

int main()
{
    Http::AccessKey first;
    assert(!first.accepts("Bearer "));
    assert(first.init() == 0);
    assert(first.value().size() == 64);
    assert(first.value().find_first_not_of("0123456789abcdef") == std::string::npos);
    const std::string authorization = "Bearer " + first.value();
    assert(first.accepts(authorization));
    assert(first.accepts("bEaReR " + first.value()));
    assert(!first.accepts(first.value()));
    assert(!first.accepts("Basic " + first.value()));
    assert(!first.accepts(authorization + "extra"));
    assert(!first.accepts(authorization.substr(0, authorization.size() - 1)));
    std::string wrong = authorization;
    wrong.back() = wrong.back() == '0' ? '1' : '0';
    assert(!first.accepts(wrong));
    assert(first.init() == 0 && first.accepts(authorization));
    Http::AccessKey next;
    assert(next.init() == 0);
    assert(next.value() != first.value());
    assert(!next.accepts(authorization));
    std::cout << "HTTP access key generation, validation and rotation: PASS\n";
}