#include <gtest/gtest.h>

#include "tinydb/version.hpp"

TEST(Version, IsDefined)
{
    EXPECT_EQ(tinydb::version(), "0.1.0");
}
