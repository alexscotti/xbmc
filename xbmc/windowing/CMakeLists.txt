set(SOURCES GraphicContext.cpp
            OSScreenSaver.cpp
            Resolution.cpp
            SymphonyVisible.cpp
            WindowSystemFactory.cpp
            WinSystem.cpp)

set(HEADERS GraphicContext.h
            OSScreenSaver.h
            Resolution.h
            SymphonyVisible.h
            WinEvents.h
            WindowSystemFactory.h
            WinSystem.h
            XBMC_events.h
            VideoSync.h)

core_add_library(windowing)
