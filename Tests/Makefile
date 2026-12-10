CXXFLAGS = -std=c++17 -Wall -Wextra -O1 -g

all: drive_test
	./drive_test

drive_test: drive_test.cpp ../Driver/EmulatedDrive.cpp ../Driver/EmulatedDrive.h
	$(CXX) $(CXXFLAGS) -o $@ drive_test.cpp ../Driver/EmulatedDrive.cpp

clean:
	rm -f drive_test

.PHONY: all clean
