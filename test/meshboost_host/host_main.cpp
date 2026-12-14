// Host entry point for the MeshBoost suites (test/test_meshboost_*), built by run.sh with plain g++ and Unity.
// The suites only exercise header-only policy code, so the TestUtil state hooks have nothing to check here.
#include "TestUtil.h"

void initializeTestEnvironment() {}
void testDelay(unsigned long) {}
void testStateCheckpoint(const char *, const char *) {}
void testAssertEnvironmentIntact(const char *) {}

void setup();

int main()
{
    setup(); // exits with UNITY_END()'s failure count
    return 1;
}
