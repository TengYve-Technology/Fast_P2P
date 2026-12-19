g++ -std=c++17 -O2 -mwindows main.cpp -o p2p.exe -lole32 -luuid -lws2_32 -msse4.2

pause

echo "Warning! This is a heavily tweaked version, so file integrity isn't guaranteed, and it can't be shared with the normal version!"

netsh int tcp set global autotuninglevel=normal

pause