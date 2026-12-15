import sys

script.removeFile("test.txt")
x = 239
script.writeToFile("test.txt", str(x))
lines = script.readAll("test.txt")
y = int(lines[0])