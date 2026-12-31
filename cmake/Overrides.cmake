# Writes the functions SRC's files replace, PPC_FUNC(sub_X), and the console functions RUNTIME's have to OUT when they
# changed
file(GLOB_RECURSE sources ${SRC}/*.cpp ${SRC}/*.h ${RUNTIME}/*.cpp)
set(overrides)
foreach(source ${sources})
    file(READ ${source} text)
    string(REGEX MATCHALL "(PPC_FUNC\\((sub_|GUEST\\()|HLE_FUNC\\(|_EXPORT\\()[0-9A-Za-z_]+" found "${text}")
    list(APPEND overrides ${found})
endforeach()
list(SORT overrides)
list(REMOVE_DUPLICATES overrides)
list(JOIN overrides "\n" lines)
file(CONFIGURE OUTPUT ${OUT} CONTENT "${lines}\n" @ONLY)
