#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

int main(int argc, char** argv) {
	bool fullscreen = false;
	for (int i = 1; i < argc; ++i) fullscreen |= std::string_view(argv[i]) == "--fullscreen";
	std::puts(fullscreen ? "fullscreen=true" : "fullscreen=false");
	if (std::getenv("KYTY_TEST_FAIL")) return 3;
	std::puts("Initialized: Graphics\nKYTY_FIRST_PRESENT");
	if (!std::getenv("KYTY_TEST_BLANK")) std::puts("KYTY_GUEST_FLIP");
	std::fflush(stdout);
	std::this_thread::sleep_for(std::chrono::milliseconds(1250));
	return 0;
}
