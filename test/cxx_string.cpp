// cxx-string: std::string builds and works through alaska++. libstdc++ (GCC 12)
// declares basic_string::_M_use_local_data always_inline and doesn't export it,
// so a caller that isn't inlined into fails to link.
#include <cstdio>
#include <string>

int main(int argc, char **argv) {
  std::string s(argv[0]);
  s += "-x";
  std::string t(100, 'a');
  t += s;
  if (t.size() != 100 + s.size() || t.compare(100, std::string::npos, s) != 0) {
    std::printf("cxx-string: bad string %zu\n", t.size());
    return 1;
  }
  std::printf("cxx-string: ok\n");
  return 0;
}
