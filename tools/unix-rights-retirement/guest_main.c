// Run the unchanged public guest contract against the native POSIX component.
// Full CI retains the independent bionic/ELF-loader execution of this fixture.
int gesher_selftest(void);

int main(void) { return gesher_selftest() == 0 ? 0 : 1; }
