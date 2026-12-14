cmake -A x64 -G "Visual Studio 16 2019" -B build -DSDL3_ROOT=.\ThirdParty\SDL3-VC
cmake --build build --config Release
pause