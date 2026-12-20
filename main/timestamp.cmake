string(TIMESTAMP build_utc "%Y-%m-%dT%H:%M:%SZ" UTC)
file(WRITE "${OUTPUT}" "#define FARID_VERSION \"${build_utc}\"\n")
