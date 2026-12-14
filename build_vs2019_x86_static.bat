cmake -S . -B build_static -A x64 -G "Visual Studio 16 2019"
cmake --build build_static --config Release
pause