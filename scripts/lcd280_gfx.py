Import("env")

env.AddBuildMiddleware(lambda node: None, "*/Arduino_ESP32SPI.cpp")
