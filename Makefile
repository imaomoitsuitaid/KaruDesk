CXX = x86_64-w64-mingw32-g++-posix
FLAGS = -std=c++20 -Os -Wall -D_WIN32_WINNT=0x0A00 -DUNICODE -D_UNICODE -ffunction-sections -fdata-sections -fno-ident -fstack-protector-strong $(EXTRA)
LIBS = -static -s -Wl,--gc-sections,--dynamicbase,--nxcompat,--high-entropy-va -lws2_32 -liphlpapi -lwinhttp -lbcrypt -lcrypt32 -ld3d11 -ldxgi -lmfplat -lmfuuid -lstrmiids -lole32 -loleaut32 -luuid -luser32 -lgdi32 -lcomctl32 -lshell32 -ladvapi32 -lwtsapi32 -lpsapi
COMMON = util crypto signal net video media host client
all: out/KaruDesk.exe out/karutest.exe
out/%.o: src/%.cpp $(wildcard src/*.h)
	@mkdir -p out
	$(CXX) $(FLAGS) -c $< -o $@
out/t_%.o: src/%.cpp $(wildcard src/*.h)
	@mkdir -p out
	$(CXX) $(FLAGS) -DKARU_TEST -c $< -o $@
out/app.o: src/app.rc src/app.manifest src/app.ico
	@mkdir -p out
	x86_64-w64-mingw32-windres -I src src/app.rc $@
out/KaruDesk.exe: $(COMMON:%=out/%.o) out/viewer.o out/service.o out/main.o out/app.o
	$(CXX) -municode -mwindows $^ -o $@ $(LIBS)
out/karutest.exe: $(COMMON:%=out/t_%.o) out/t_test.o
	$(CXX) -municode $^ -o $@ $(LIBS)
clean:
	rm -rf out
