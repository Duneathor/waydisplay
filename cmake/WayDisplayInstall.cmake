include(GNUInstallDirs)

if(TARGET waydisplay_client_sdl)
    install(FILES src/client/icons/waydisplay.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
        RENAME waydisplay-client.svg COMPONENT Runtime
    )
    install(FILES src/client/icons/waydisplay-client.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications COMPONENT Runtime
    )
    install(TARGETS waydisplay_client_sdl
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT Runtime
    )
endif()

if(TARGET waydisplay_server_wlroots)
    install(TARGETS waydisplay_server_wlroots
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT Runtime
    )
endif()

if(TARGET waydisplay_security_tool)
    install(TARGETS waydisplay_security_tool RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Runtime)
endif()

install(FILES
    LICENSE
    README.md
    BUILDING.md
    SECURITY.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR}
    COMPONENT Documentation
)

install(DIRECTORY docs/
    DESTINATION ${CMAKE_INSTALL_DOCDIR}
    COMPONENT Documentation
    FILES_MATCHING PATTERN "*.md"
)

foreach(_waydisplay_doc_dir IN ITEMS packaging/rocky packaging/rhel packaging/ubuntu tests/fixtures)
    install(FILES ${_waydisplay_doc_dir}/README.md
        DESTINATION ${CMAKE_INSTALL_DOCDIR}/${_waydisplay_doc_dir}
        COMPONENT Documentation
        OPTIONAL
    )
endforeach()
