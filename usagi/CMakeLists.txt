cmake_minimum_required(VERSION 3.16)

project(usagi LANGUAGES CXX)

# FORCE DYNAMIC LINKING - Disable all static Qt configurations
message(STATUS "Configuring usagi for DYNAMIC Qt linking")
set(QT_IS_STATIC FALSE)

# Remove any QT_STATIC definitions
remove_definitions(-DQT_STATIC)
remove_definitions(-DQT_STATICPLUGIN)

# Explicitly define QT_SHARED to force dynamic linking
add_compile_definitions(QT_SHARED)

# Enable automatic MOC
set(CMAKE_AUTOMOC ON)

# Source files
set(SOURCES
    src/anidbapi.cpp
    src/mask.cpp
    src/myanidbapi.cpp
    src/main.cpp
    src/window.cpp
    src/hashercoordinator.cpp
    src/hasherthread.cpp
    src/hasherthreadpool.cpp
    src/hash/md4.cpp
    src/hash/ed2k.cpp
    src/hash/filehashsession.cpp
    src/torrentmetadata.cpp
    src/torrentmatcher.cpp
    src/torrentmatcherworker.cpp
    src/anidbapi_settings.cpp
    src/Qt-AES-master/qaesencryption.cpp
    src/crashlog.cpp
    src/epno.cpp
    src/aired.cpp
    src/directorywatcher.cpp
    src/logger.cpp
    src/mainlooppping.cpp
    src/playbackmanager.cpp
    src/playbuttondelegate.cpp
    src/animecard.cpp
    src/animechain.cpp
    src/animefilter.cpp
    src/flowlayout.cpp
    src/mylistcardmanager.cpp
    src/mylistfiltersidebar.cpp
    src/watchchunkmanager.cpp
    src/virtualflowlayout.cpp
    src/watchsessionmanager.cpp
    src/applicationsettings.cpp
    src/progresstracker.cpp
    src/localfileinfo.cpp
    src/anidbfileinfo.cpp
    src/anidbanimeinfo.cpp
    src/anidbepisodeinfo.cpp
    src/anidbgroupinfo.cpp
    src/hashingtask.cpp
    src/animemetadatacache.cpp
    src/sessioninfo.cpp
    src/truncatedresponseinfo.cpp
    src/filehashinfo.cpp
    src/replywaiter.cpp
    src/taginfo.cpp
    src/cardfileinfo.cpp
    src/cardepisodeinfo.cpp
    src/animestats.cpp
    src/cachedanimedata.cpp
    src/relationdata.cpp
    src/trayiconmanager.cpp
    src/unknownfilesmanager.cpp
    src/autofetchmanager.cpp
    src/directorywatchermanager.cpp
    src/traysettingsmanager.cpp
    src/deletionlockmanager.cpp
    src/factorweightlearner.cpp
    src/grouppreferencemanager.cpp
    src/hybriddeletionclassifier.cpp
    src/deletionqueue.cpp
    src/deletionhistorymanager.cpp
    src/currentchoicewidget.cpp
)

# Header files
set(HEADERS
    src/anidbapi.h
    src/mask.h
    src/main.h
    src/window.h
    src/hashercoordinator.h
    src/hasherthread.h
    src/hasherthreadpool.h
    src/hash/md4.h
    src/hash/ed2k.h
    src/hash/filehashsession.h
    src/torrentfilehash.h
    src/torrentmetadata.h
    src/torrentmatcher.h
    src/torrentmatcherworker.h
    src/torrentmatchinfo.h
    src/Qt-AES-master/qaesencryption.h
    src/crashlog.h
    src/epno.h
    src/aired.h
    src/directorywatcher.h
    src/logger.h
    src/mainlooppping.h
    src/playbackmanager.h
    src/playbuttondelegate.h
    src/animecard.h
    src/animechain.h
    src/animefilter.h
    src/flowlayout.h
    src/mylistcardmanager.h
    src/mylistfiltersidebar.h
    src/watchchunkmanager.h
    src/animeutils.h
    src/uicolors.h
    src/virtualflowlayout.h
    src/watchsessionmanager.h
    src/applicationsettings.h
    src/progresstracker.h
    src/localfileinfo.h
    src/anidbfileinfo.h
    src/anidbanimeinfo.h
    src/anidbepisodeinfo.h
    src/anidbgroupinfo.h
    src/hashingtask.h
    src/animemetadatacache.h
    src/sessioninfo.h
    src/truncatedresponseinfo.h
    src/filehashinfo.h
    src/replywaiter.h
    src/taginfo.h
    src/cardfileinfo.h
    src/cardepisodeinfo.h
    src/animestats.h
    src/cachedanimedata.h
    src/relationdata.h
    src/trayiconmanager.h
    src/unknownfilesmanager.h
    src/autofetchmanager.h
    src/directorywatchermanager.h
    src/traysettingsmanager.h
    src/deletionlock.h
    src/deletioncandidate.h
    src/deletionhistoryentry.h
    src/deletionlockmanager.h
    src/factorweightlearner.h
    src/grouppreferencemanager.h
    src/hybriddeletionclassifier.h
    src/deletionqueue.h
    src/deletionhistorymanager.h
    src/currentchoicewidget.h
)

# Create executable
if(WIN32)
    add_executable(usagi ${SOURCES} ${HEADERS} usagi.rc)
else()
    add_executable(usagi ${SOURCES} ${HEADERS})
endif()

# Link Qt libraries - DYNAMIC LINKING ONLY
# Simplified linking for dynamic Qt builds
target_link_libraries(usagi PRIVATE
    Qt6::Widgets
    Qt6::Network
    Qt6::Sql
    Qt6::Gui
    Qt6::Core
    z
)

# Link platform-specific libraries
if(WIN32)
    # Only dbghelp for crash logging
    target_link_libraries(usagi PRIVATE dbghelp)
    
    # Build as a GUI application so launching usagi.exe does not open a
    # background console window. Runtime logs remain in the UI Log tab.
    set_target_properties(usagi PROPERTIES WIN32_EXECUTABLE TRUE)
    target_link_options(usagi PRIVATE
        "-Wl,--subsystem,windows"
    )
endif()

# Include directories
target_include_directories(usagi PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Copy icon files to build output directory for runtime loading
add_custom_command(TARGET usagi POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/usagi.ico
        $<TARGET_FILE_DIR:usagi>/usagi.ico
    COMMENT "Copying usagi.ico to output directory"
)

add_custom_command(TARGET usagi POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/../usagi.png
        $<TARGET_FILE_DIR:usagi>/usagi.png
    COMMENT "Copying usagi.png to output directory"
)
