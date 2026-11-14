#include <iostream>

#include "tinydb/version.hpp"

int main()
{
    std::cout << "TinyDB " << tinydb::version() << " (development scaffold)\n";
    return 0;
}
