file(STRINGS "install_manifest.txt" files)
foreach(path IN LISTS files)
    file(REMOVE "$ENV{DESTDIR}${path}")
endforeach()
