CXX ?= g++
WS := ../components/weather_station
CXXFLAGS := -std=c++17 -O2 -Wall -MMD -MP -I. -I$(WS)

OBJS := sim_main.o png.o env.o parse.o ws_snake.o ws_snake_ai.o ws_core.o ws_destruction.o
DEPS := $(OBJS:.o=.d)

snake_sim: $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

ws_%.o: $(WS)/ws_%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(DEPS) snake_sim

-include $(DEPS)

.PHONY: clean
