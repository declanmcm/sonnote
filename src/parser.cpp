#include "parser.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cctype>

namespace {

enum Code : uint8_t {
  CONST, LOAD,
  NEG, NOT,
  ADD, SUB, MUL, DIV, MOD, POW,
  EQ, NE, LT, LE, GT, GE, AND, OR,
  SELECT,
  SIN, COS, TAN, ASIN, ACOS, ATAN, ATAN2, SINH, COSH, TANH,
  EXP, LOG, LOG2, LOG10, SQRT, ABS, SIGN, FLOOR, CEIL, ROUND, FRACT,
  MIN, MAX, CLAMP, MIX, STEP, SMOOTHSTEP, NOISE,
  NUM_CODES
};

// How many stack values each instruction consumes.
constexpr uint8_t kArity[NUM_CODES] = {
  0, 0,              // CONST LOAD
  1, 1,              // NEG NOT
  2, 2, 2, 2, 2, 2,  // ADD SUB MUL DIV MOD POW
  2, 2, 2, 2, 2, 2, 2, 2,
  3,                 // SELECT
  1, 1, 1, 1, 1, 1, 2, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  2, 2, 3, 3, 2, 3, 1,
};

struct Func { const char* name; Code code; };
constexpr Func kFuncs[] = {
  {"sin", SIN}, {"cos", COS}, {"tan", TAN}, {"asin", ASIN}, {"acos", ACOS},
  {"atan", ATAN}, {"atan2", ATAN2}, {"sinh", SINH}, {"cosh", COSH},
  {"tanh", TANH}, {"exp", EXP}, {"log", LOG}, {"log2", LOG2},
  {"log10", LOG10}, {"sqrt", SQRT}, {"abs", ABS}, {"sign", SIGN},
  {"floor", FLOOR}, {"ceil", CEIL}, {"round", ROUND}, {"fract", FRACT},
  {"pow", POW}, {"mod", MOD}, {"min", MIN}, {"max", MAX}, {"clamp", CLAMP},
  {"mix", MIX}, {"step", STEP}, {"smoothstep", SMOOTHSTEP}, {"noise", NOISE},
};

constexpr double kPi = 3.14159265358979323846;

// Floored modulo, so mod(-0.25, 1) == 0.75 (what you want for looping time).
inline double fmodFloor(double x, double y) { return x - y * std::floor(x / y); }

// Smooth 1D value noise in [-1, 1].
inline double hashLattice(int64_t i) {
  uint64_t h = (uint64_t)i * 0x9E3779B97F4A7C15ull;
  h ^= h >> 33; h *= 0xFF51AFD7ED558CCDull;
  h ^= h >> 33; h *= 0xC4CEB9FE1A85EC53ull;
  h ^= h >> 33;
  return (double)(h >> 11) * (2.0 / 9007199254740992.0) - 1.0;
}
inline double noise1(double x) {
  double fl = std::floor(x);
  double f = x - fl;
  int64_t i = (int64_t)fl;
  double u = f * f * (3.0 - 2.0 * f);
  double a = hashLattice(i), b = hashLattice(i + 1);
  return a + (b - a) * u;
}

double run(const Expr::Op* op, const Expr::Op* end, const double* vars) {
  double st[Expr::kMaxStack];
  int sp = 0;
  for (; op != end; ++op) {
    switch (op->code) {
      case CONST: st[sp++] = op->imm; continue;
      case LOAD:  st[sp++] = vars[op->slot]; continue;
      default: break;
    }
    const int n = kArity[op->code];
    sp -= n;
    double* a = st + sp;
    double r = 0;
    switch (op->code) {
      case NEG:   r = -a[0]; break;
      case NOT:   r = a[0] == 0.0; break;
      case ADD:   r = a[0] + a[1]; break;
      case SUB:   r = a[0] - a[1]; break;
      case MUL:   r = a[0] * a[1]; break;
      case DIV:   r = a[0] / a[1]; break;
      case MOD:   r = fmodFloor(a[0], a[1]); break;
      case POW:   r = std::pow(a[0], a[1]); break;
      case EQ:    r = a[0] == a[1]; break;
      case NE:    r = a[0] != a[1]; break;
      case LT:    r = a[0] < a[1]; break;
      case LE:    r = a[0] <= a[1]; break;
      case GT:    r = a[0] > a[1]; break;
      case GE:    r = a[0] >= a[1]; break;
      case AND:   r = a[0] != 0.0 && a[1] != 0.0; break;
      case OR:    r = a[0] != 0.0 || a[1] != 0.0; break;
      case SELECT: r = a[0] != 0.0 ? a[1] : a[2]; break;
      case SIN:   r = std::sin(a[0]); break;
      case COS:   r = std::cos(a[0]); break;
      case TAN:   r = std::tan(a[0]); break;
      case ASIN:  r = std::asin(a[0]); break;
      case ACOS:  r = std::acos(a[0]); break;
      case ATAN:  r = std::atan(a[0]); break;
      case ATAN2: r = std::atan2(a[0], a[1]); break;
      case SINH:  r = std::sinh(a[0]); break;
      case COSH:  r = std::cosh(a[0]); break;
      case TANH:  r = std::tanh(a[0]); break;
      case EXP:   r = std::exp(a[0]); break;
      case LOG:   r = std::log(a[0]); break;
      case LOG2:  r = std::log2(a[0]); break;
      case LOG10: r = std::log10(a[0]); break;
      case SQRT:  r = std::sqrt(a[0]); break;
      case ABS:   r = std::fabs(a[0]); break;
      case SIGN:  r = (a[0] > 0) - (a[0] < 0); break;
      case FLOOR: r = std::floor(a[0]); break;
      case CEIL:  r = std::ceil(a[0]); break;
      case ROUND: r = std::round(a[0]); break;
      case FRACT: r = a[0] - std::floor(a[0]); break;
      case MIN:   r = a[1] < a[0] ? a[1] : a[0]; break;
      case MAX:   r = a[1] > a[0] ? a[1] : a[0]; break;
      case CLAMP: r = a[0] < a[1] ? a[1] : (a[0] > a[2] ? a[2] : a[0]); break;
      case MIX:   r = a[0] + (a[1] - a[0]) * a[2]; break;
      case STEP:  r = a[1] < a[0] ? 0.0 : 1.0; break;
      case SMOOTHSTEP: {
        double x = (a[2] - a[0]) / (a[1] - a[0]);
        x = x < 0 ? 0 : (x > 1 ? 1 : x);
        r = x * x * (3.0 - 2.0 * x);
        break;
      }
      case NOISE: r = noise1(a[0]); break;
      default: break;
    }
    st[sp++] = r;
  }
  return sp > 0 ? st[sp - 1] : 0.0;
}

bool isIdentStart(char c) { return std::isalpha((unsigned char)c) || c == '_'; }
bool isIdentChar(char c)  { return std::isalnum((unsigned char)c) || c == '_'; }

// Recursive descent, lowest precedence first:
//   ternary  := or ('?' ternary ':' ternary)?
//   or       := and ('||' and)*
//   and      := equality ('&&' equality)*
//   equality := compare (('=='|'!=') compare)*
//   compare  := additive (('<'|'<='|'>'|'>=') additive)*
//   additive := term (('+'|'-') term)*
//   term     := unary (('*'|'/'|'%') unary)*
//   unary    := ('-'|'+'|'!') unary | power
//   power    := primary ('^' unary)?          right-associative
//   primary  := number [implicit-mul power] | name | name '(' args ')' | '(' ternary ')'
struct Parser {
  std::string_view s;
  size_t pos = 0;
  int depth = 0;
  const std::vector<std::vector<std::string_view>>& names;   // per slot: name and aliases
  std::vector<Expr::Op>& code;
  std::string err;

  bool failed() const { return !err.empty(); }

  void fail(const std::string& msg, size_t at) {
    if (failed()) return;
    err = msg + " at column " + std::to_string(at + 1);
  }

  void skipWs() {
    while (pos < s.size() && std::isspace((unsigned char)s[pos])) pos++;
  }

  // Consume `tok` if it is next (after whitespace).
  bool accept(std::string_view tok) {
    skipWs();
    if (s.substr(pos, tok.size()) != tok) return false;
    pos += tok.size();
    return true;
  }

  // Like accept, but not when the next char would make a longer operator,
  // e.g. '<' must not match the start of '<='.
  bool acceptNot(std::string_view tok, char notNext) {
    skipWs();
    if (s.substr(pos, tok.size()) != tok) return false;
    if (pos + tok.size() < s.size() && s[pos + tok.size()] == notNext) return false;
    pos += tok.size();
    return true;
  }

  void expect(char c) {
    skipWs();
    if (pos < s.size() && s[pos] == c) { pos++; return; }
    if (pos >= s.size()) fail(std::string("expected '") + c + "' but the expression ended", pos);
    else fail(std::string("expected '") + c + "' but found '" + s[pos] + "'", pos);
  }

  // Emit an instruction, folding it into a constant when all its operands
  // are constants. Every expression's code ends with its own root
  // instruction, so if the last n instructions are all CONST they are
  // exactly the n operands.
  void emit(Code c, uint16_t slot = 0, double imm = 0) {
    const int n = kArity[c];
    if (c != CONST && c != LOAD && (int)code.size() >= n) {
      bool allConst = true;
      for (int i = 0; i < n; i++)
        if (code[code.size() - 1 - i].code != CONST) { allConst = false; break; }
      if (allConst) {
        Expr::Op tmp[4];
        for (int i = 0; i < n; i++) tmp[i] = code[code.size() - n + i];
        tmp[n] = {c, 0, 0};
        double v = run(tmp, tmp + n + 1, nullptr);
        code.resize(code.size() - n);
        code.push_back({CONST, 0, v});
        return;
      }
    }
    code.push_back({c, slot, imm});
  }

  void ternary() {
    if (++depth > 200) { fail("expression nested too deeply", pos); return; }
    orExpr();
    if (accept("?")) {
      ternary();
      expect(':');
      ternary();
      emit(SELECT);
    }
    depth--;
  }

  void orExpr() {
    andExpr();
    while (!failed() && accept("||")) { andExpr(); emit(OR); }
  }

  void andExpr() {
    equality();
    while (!failed() && accept("&&")) { equality(); emit(AND); }
  }

  void equality() {
    compare();
    while (!failed()) {
      if (accept("==")) { compare(); emit(EQ); }
      else if (accept("!=")) { compare(); emit(NE); }
      else break;
    }
  }

  void compare() {
    additive();
    while (!failed()) {
      if (accept("<=")) { additive(); emit(LE); }
      else if (accept(">=")) { additive(); emit(GE); }
      else if (accept("<")) { additive(); emit(LT); }
      else if (accept(">")) { additive(); emit(GT); }
      else break;
    }
  }

  void additive() {
    term();
    while (!failed()) {
      if (accept("+")) { term(); emit(ADD); }
      else if (accept("-")) { term(); emit(SUB); }
      else break;
    }
  }

  void term() {
    unary();
    while (!failed()) {
      if (accept("*")) { unary(); emit(MUL); }
      else if (accept("/")) { unary(); emit(DIV); }
      else if (accept("%")) { unary(); emit(MOD); }
      else break;
    }
  }

  void unary() {
    if (++depth > 200) { fail("expression nested too deeply", pos); return; }
    if (accept("-")) { unary(); emit(NEG); }
    else if (accept("+")) { unary(); }
    else if (acceptNot("!", '=')) { unary(); emit(NOT); }
    else power();
    depth--;
  }

  void power() {
    bool wasNumber = primary();
    if (failed()) return;
    // 2beat, 3(t + 1), 2a^(2): a number directly followed by a name or '('.
    if (wasNumber && pos < s.size() && (isIdentStart(s[pos]) || s[pos] == '(')) {
      power();
      emit(MUL);
      return;
    }
    if (accept("^")) { unary(); emit(POW); }
  }

  // Returns true if the primary was a number literal.
  bool primary() {
    skipWs();
    if (pos >= s.size()) { fail("expected a value but the expression ended", pos); return false; }
    const char c = s[pos];
    const size_t start = pos;

    if (std::isdigit((unsigned char)c) ||
        (c == '.' && pos + 1 < s.size() && std::isdigit((unsigned char)s[pos + 1]))) {
      double v = 0;
      auto [p, ec] = std::from_chars(s.data() + pos, s.data() + s.size(), v);
      if (ec == std::errc::result_out_of_range) { fail("number out of range", start); return false; }
      if (ec != std::errc()) { fail("bad number", start); return false; }
      pos = p - s.data();
      emit(CONST, 0, v);
      return true;
    }

    if (c == '(') {
      pos++;
      ternary();
      expect(')');
      return false;
    }

    if (isIdentStart(c)) {
      while (pos < s.size() && isIdentChar(s[pos])) pos++;
      // A rank after a semicolon belongs to the name: vel2;3
      if (pos + 1 < s.size() && s[pos] == ';' && std::isdigit((unsigned char)s[pos + 1])) {
        pos++;
        while (pos < s.size() && std::isdigit((unsigned char)s[pos])) pos++;
      }
      std::string_view name = s.substr(start, pos - start);

      skipWs();
      if (pos < s.size() && s[pos] == '(') {
        for (const Func& f : kFuncs) {
          if (name != f.name) continue;
          pos++;
          const int want = kArity[f.code];
          int got = 0;
          skipWs();
          if (!(pos < s.size() && s[pos] == ')')) {
            do { ternary(); got++; } while (!failed() && accept(","));
          }
          if (failed()) return false;
          expect(')');
          if (got != want) {
            fail(std::string(f.name) + " takes " + std::to_string(want) +
                 (want == 1 ? " argument" : " arguments") + ", got " + std::to_string(got), start);
            return false;
          }
          emit(f.code);
          return false;
        }
        fail("unknown function '" + std::string(name) + "'", start);
        return false;
      }

      for (size_t i = 0; i < names.size(); i++)
        for (std::string_view n : names[i])
          if (n == name) { emit(LOAD, (uint16_t)i); return false; }

      if (name == "pi")  { emit(CONST, 0, kPi); return false; }
      if (name == "tau") { emit(CONST, 0, 2 * kPi); return false; }
      if (name == "e")   { emit(CONST, 0, 2.71828182845904523536); return false; }

      std::string msg = "unknown name '" + std::string(name) + "'";
      if (!names.empty()) {
        msg += " (variables:";
        const size_t shown = std::min<size_t>(names.size(), 10);
        for (size_t i = 0; i < shown; i++) msg += (i ? ", " : " ") + std::string(names[i][0]);
        if (shown < names.size()) msg += ", ...";
        msg += ")";
      }
      fail(msg, start);
      return false;
    }

    fail(std::string("unexpected '") + c + "'", pos);
    return false;
  }
};

}  // namespace

bool Expr::compile(std::string_view src, std::initializer_list<std::string_view> vars) {
  return compile(src, std::vector<std::string_view>(vars));
}

bool Expr::compile(std::string_view src, const std::vector<std::string_view>& vars) {
  code.clear();
  err.clear();

  // "beat|b" declares one variable with an alias.
  std::vector<std::vector<std::string_view>> names;
  for (std::string_view v : vars) {
    std::vector<std::string_view> alts;
    size_t from = 0;
    while (true) {
      size_t bar = v.find('|', from);
      alts.push_back(v.substr(from, bar == std::string_view::npos ? std::string_view::npos : bar - from));
      if (bar == std::string_view::npos) break;
      from = bar + 1;
    }
    names.push_back(std::move(alts));
  }
  if (names.size() > 65535) { err = "too many variables"; return false; }

  Parser p{src, 0, 0, names, code, {}};
  p.skipWs();
  if (p.pos >= src.size()) {
    p.fail("empty expression", 0);
  } else {
    p.ternary();
    p.skipWs();
    if (!p.failed() && p.pos < src.size())
      p.fail(std::string("unexpected '") + src[p.pos] + "'", p.pos);
  }

  if (!p.failed()) {
    int depth = 0, maxDepth = 0;
    for (const Op& op : code) {
      depth += 1 - kArity[op.code];
      if (depth > maxDepth) maxDepth = depth;
    }
    if (maxDepth > kMaxStack) p.err = "expression too complex (needs a stack of " + std::to_string(maxDepth) + ")";
  }

  if (p.failed()) {
    err = std::move(p.err);
    code.clear();
    return false;
  }
  return true;
}

double Expr::eval(const double* vars) const {
  if (code.size() == 1 && code[0].code == CONST) return code[0].imm;
  return run(code.data(), code.data() + code.size(), vars);
}

bool Expr::isConstant() const {
  for (const Op& op : code)
    if (op.code == LOAD) return false;
  return true;
}

void Expr::usedVars(std::vector<int>& out) const {
  out.clear();
  for (const Op& op : code)
    if (op.code == LOAD) out.push_back(op.slot);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
}

bool Expr::usesVar(int index) const {
  for (const Op& op : code)
    if (op.code == LOAD && op.slot == index) return true;
  return false;
}
