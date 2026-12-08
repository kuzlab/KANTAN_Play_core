SRC = ../../main/livemachine
CXXFLAGS = -std=c++17 -O1 -g -Wall -Wextra -DLM_HOST_TEST -fsanitize=address,undefined

lm_host_test: lm_host_test.cpp $(wildcard $(SRC)/*.cpp) $(wildcard $(SRC)/*.hpp)
	$(CXX) $(CXXFLAGS) -o $@ lm_host_test.cpp $(SRC)/lm_music.cpp $(SRC)/lm_features.cpp $(SRC)/lm_generator.cpp $(SRC)/lm_solo.cpp $(SRC)/lm_engine.cpp $(SRC)/lm_mic.cpp

test: lm_host_test
	./lm_host_test

clean:
	rm -f lm_host_test lm_demo.mid
