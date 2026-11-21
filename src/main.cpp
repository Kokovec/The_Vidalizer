#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include "ui/app.h"

int main(int, char**)
{
    vid::ui::App app;
    if (!app.init()) return 1;
    return app.run();
}
