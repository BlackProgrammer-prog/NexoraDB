# Explicit packaging component only. Never register/start services from a build.
install(FILES nexoradb.service nexoradb-updater.service
    DESTINATION lib/systemd/system COMPONENT service-units EXCLUDE_FROM_ALL)
install(FILES server.env.example updater.json.example installation.json.example
    DESTINATION share/nexoradb/service-examples COMPONENT service-units EXCLUDE_FROM_ALL)
