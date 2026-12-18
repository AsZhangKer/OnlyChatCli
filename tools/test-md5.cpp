#include <cstdio>
#include "md5.hpp"
int main() {
    printf("md5('abc')      = %s\n", mist::md5Hex("abc").c_str());
    printf("md5('')         = %s\n", mist::md5Hex("").c_str());
    printf("uuid(Notch)     = %s\n", mist::offlineUuid("Notch").c_str());
    printf("uuid(Player)    = %s\n", mist::offlineUuid("Player").c_str());
    return 0;
}
