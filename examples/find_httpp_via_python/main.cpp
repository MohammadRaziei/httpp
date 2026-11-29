#include <httpp.h>

int main() {
    httpp::url u = httpp::url::parse("http://example.com/hello");
    httpp::print("httpp found and linked OK. host = ", u.host());
    return 0;
}
