#include "app/engine.h"

int main(int argc, char** argv) {
    kairn::Engine engine;
    if (!engine.init(argc, argv)) return engine.exitCode;
    engine.run();
    return 0;
}
