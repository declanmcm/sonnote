#ifndef INCLUDE_PARSER_HPP
#define INCLUDE_PARSER_HPP

// A small expression language, compiled to a flat stack program.
//
//   numbers      3   0.25   1e-3   .5
//   variables    whatever names the caller passes to compile()
//   constants    pi  tau  e
//   operators    + - * / % ^   == != < <= > >=   && || !   cond ? a : b
//                (^ binds tighter than unary minus: -2^2 == -4)
//                a number directly before a name or '(' multiplies: 2beat, 3(t+1)
//   functions    sin cos tan asin acos atan atan2(y,x) sinh cosh tanh
//                exp log log2 log10 sqrt abs sign floor ceil round fract
//                pow(x,y) mod(x,y) min(a,b) max(a,b) clamp(x,lo,hi)
//                mix(a,b,f) step(edge,x) smoothstep(e0,e1,x) noise(x)
//
// Comparisons and logic give 1 or 0; anything non-zero counts as true.
// Both sides of ?: are evaluated (every function is pure, so only the cost
// differs). Constant parts are folded at compile time, and eval() never
// allocates, so it is safe to call from the audio thread.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <initializer_list>

class Expr {
public:
  // Compile `src`. Variable i in eval()'s array is the name vars[i];
  // "beat|b" gives a variable an alias.
  // On failure returns false, error() says why and where, and eval() gives 0.
  bool compile(std::string_view src, std::initializer_list<std::string_view> vars);
  bool compile(std::string_view src, const std::vector<std::string_view>& vars);

  double eval(const double* vars) const;

  bool ok() const { return err.empty(); }
  const std::string& error() const { return err; }
  bool isConstant() const;        // true if no variable is used
  bool usesVar(int index) const;
  void usedVars(std::vector<int>& out) const;   // each variable index used, once, ascending

  static constexpr int kMaxStack = 64;

  struct Op {
    uint8_t code;
    uint16_t slot;  // variable index for LOAD
    double imm;     // value for CONST
  };

private:
  std::vector<Op> code;
  std::string err;
};

// The expression attached to an Event: variables are `beat` (or `b`) and
// `t` (or `time`).
struct ArithTree {
  Expr expr;

  ArithTree() = default;
  explicit ArithTree(std::string_view src) {
    expr.compile(src, {"beat|b", "t|time"});
  }

  float evaluate(float beat, float t) const {
    double v[2] = {beat, t};
    return (float)expr.eval(v);
  }
  bool isConstant() const { return expr.isConstant(); }
};

#endif
