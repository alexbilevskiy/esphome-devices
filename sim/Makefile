CXX ?= g++
WS := ../components/weather_station
CXXFLAGS := -std=c++17 -O2 -Wall -I. -I$(WS)

OBJS := sim_main.o png.o env.o parse.o ws_snake.o ws_snake_ai.o ws_core.o ws_destruction.o

snake_sim: $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

ws_%.o: $(WS)/ws_%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) snake_sim

.PHONY: clean
