-- threejs-scene: evaluate a three.js scene module (the JavaScript file that
-- builds an Object3D tree, e.g. `export function createScene()`) without a
-- JavaScript engine, then bake world transforms into mesh geometry and export
-- Wavefront OBJ.
--
-- Three layers:
--   1. a small JavaScript interpreter (the subset scene files use: const/let/
--      var, functions and arrows, for/while/if/switch, template literals,
--      arrays, objects, Math, new, method calls);
--   2. a three.js runtime written from the three.js sources: Vector2/3,
--      Euler, Quaternion, Matrix4, Object3D/Group/Mesh/InstancedMesh, and the
--      primitive geometries (Box, Cylinder, Cone, Sphere, Torus, Plane,
--      Circle, Ring, Lathe, BufferGeometry). The generators reproduce three.js
--      vertex order and store positions as float32, as three.js does, so the
--      exported vertices match a three.js export;
--   3. scene-graph export: world matrices (updateMatrixWorld), InstancedMesh
--      expansion (matrixWorld * instanceMatrix), optional Y-up -> Z-up axis
--      conversion, part partitioning (named groups, nearest named ancestor),
--      streamed OBJ writing, and a resumable per-part exporter.
local M = {}

-- The scene interpreter allocates many short-lived tables; a shorter GC pause
-- (150% instead of 200%) keeps the heap near its live size on the 1 MB
-- sandbox, at a few percent of run time.
collectgarbage("setpause", 150)

local floor, sqrt, sin, cos, abs = math.floor, math.sqrt, math.sin, math.cos, math.abs
local spack, sunpack = string.pack, string.unpack
local fmt, concat = string.format, table.concat
local unpack = table.unpack

-- Round a double to the nearest float32 (ties to even), as a Float32Array
-- store does, without allocating: add and subtract a constant whose ulp is
-- the float32 ulp at x's binade. P2[e] = 2^e.
local P2 = {}                               -- P2[e + 161] = 2^e (array part, no hash)
for e = -160, 160 do P2[e + 161] = 2.0 ^ e end
local LOG2 = math.log(2)
local function f32(x)
  if x == 0 or x ~= x then return x end
  local ax = x < 0 and -x or x
  if ax == math.huge then return x end
  local e = floor(math.log(ax) / LOG2)
  if e < -150 then return x * 0.0 end
  if e > 127 then return x end
  if P2[e + 161] > ax then e = e - 1 elseif P2[e + 162] <= ax then e = e + 1 end
  if e < -126 then e = -126 end              -- float32 subnormals share the 2^-149 ulp
  local c = 1.5 * P2[e + 190]
  return (x + c) - c
end
M.f32 = f32

-- ======================================================================
-- 1. JavaScript subset: lexer
-- ======================================================================
local NULL = setmetatable({}, { __name = "null", __tostring = function() return "null" end })
local UNDEF = setmetatable({}, { __name = "undefined" })   -- declared, no value
M.NULL = NULL

local PUNCT = { "===", "!==", "**=", "...", ">>>", "&&=", "||=", "??=",
  "=>", "==", "!=", "<=", ">=", "&&", "||", "??", "?.", "++", "--", "+=", "-=", "*=", "/=", "%=",
  "**", "<<", ">>", "|=", "&=", "^=",
  "{", "}", "(", ")", "[", "]", ";", ",", "<", ">", "+", "-", "*", "/", "%", "!", "?", ":", ".", "=", "&", "|", "^", "~" }

-- punctuators by length (PUNCT lists every 3-character one before the
-- 2-character ones before single characters, so longest match = list order)
local PSET = { {}, {}, {} }
for _, p in ipairs(PUNCT) do PSET[#p][p] = true end

local function lex(src)
  -- tokens live in parallel arrays (a table per token would cost ~200 bytes
  -- each); toks[i] builds a {t, v, nl, pos} view on demand
  local TT, TV, TNL, TPOS, nt = {}, {}, {}, {}, 0
  local i, n = 1, #src
  local nl = false
  local function push(t, v) nt = nt + 1; TT[nt] = t; TV[nt] = v; TNL[nt] = nl; TPOS[nt] = i; nl = false end
  local sfind, ssub, smatch = string.find, string.sub, string.match
  while i <= n do
    local c = ssub(src, i, i)
    if c == "\n" or c == " " or c == "\t" or c == "\r" or c == "\f" or c == "\v" then
      -- a whitespace run in one step; it counts as a line break if it has one
      local e = select(2, sfind(src, "^%s+", i))
      if not nl and sfind(src, "^[ \t\r\f\v]*\n", i) then nl = true end
      i = e + 1
    elseif ssub(src, i, i + 1) == "//" then
      local j = src:find("\n", i, true) or n + 1; i = j
    elseif src:sub(i, i + 1) == "/*" then
      local j = src:find("*/", i + 2, true) or n - 1
      if src:sub(i, j):find("\n", 1, true) then nl = true end
      i = j + 2
    elseif smatch(c, "[%a_$]") then
      local w = smatch(src, "^[%a_$][%w_$]*", i)
      push("id", w); i = i + #w
    elseif c:match("%d") or (c == "." and src:sub(i + 1, i + 1):match("%d")) then
      local s = src:match("^0[xX][%x_]+", i) or src:match("^0[bB][01_]+", i) or src:match("^0[oO][0-7_]+", i)
      local v
      if s then
        local body = s:sub(3):gsub("_", "")
        local base = ({ x = 16, X = 16, b = 2, B = 2, o = 8, O = 8 })[s:sub(2, 2)]
        v = tonumber(body, base) + 0.0
      else
        s = src:match("^[%d_]*%.?[%d_]*[eE][-+]?%d+", i) or src:match("^[%d_]*%.?[%d_]*", i)
        v = tonumber((s:gsub("_", ""))) + 0.0
      end
      push("num", v); i = i + #s
    elseif c == '"' or c == "'" then
      local out, j = {}, i + 1
      while j <= n do
        local d = src:sub(j, j)
        if d == c then break end
        if d == "\\" then
          local e = src:sub(j + 1, j + 1)
          local map = { n = "\n", t = "\t", r = "\r", ["0"] = "\0", b = "\b", f = "\f", v = "\v" }
          if e == "u" then
            local hex = src:match("^%x%x%x%x", j + 2)
            local cp = tonumber(hex or "3f", 16)
            out[#out + 1] = cp < 128 and string.char(cp) or "?"; j = j + 6
          elseif e == "x" then
            out[#out + 1] = string.char(tonumber(src:sub(j + 2, j + 3), 16)); j = j + 4
          elseif e == "\n" then j = j + 2
          else out[#out + 1] = map[e] or e; j = j + 2 end
        else out[#out + 1] = d; j = j + 1 end
      end
      push("str", concat(out)); i = j + 1
    elseif c == "`" then
      -- template literal: parts = { "text", {src=expr}, "text", ... }
      local parts, buf, j = {}, {}, i + 1
      while j <= n do
        local d = src:sub(j, j)
        if d == "`" then break end
        if d == "\\" then
          local e = src:sub(j + 1, j + 1)
          buf[#buf + 1] = ({ n = "\n", t = "\t" })[e] or e; j = j + 2
        elseif d == "$" and src:sub(j + 1, j + 1) == "{" then
          parts[#parts + 1] = concat(buf); buf = {}
          local depth, k = 1, j + 2
          while k <= n and depth > 0 do
            local e = src:sub(k, k)
            if e == "{" then depth = depth + 1 elseif e == "}" then depth = depth - 1 end
            k = k + 1
          end
          parts[#parts + 1] = { src = src:sub(j + 2, k - 2) }
          j = k
        else buf[#buf + 1] = d; j = j + 1 end
      end
      parts[#parts + 1] = concat(buf)
      push("tmpl", parts); i = j + 1
    else
      local matched
      for len = 3, 1, -1 do
        local p = ssub(src, i, i + len - 1)
        if #p == len and PSET[len][p] then matched = p; break end
      end
      if not matched then error(fmt("js: unexpected character '%s' at byte %d", c, i)) end
      push("p", matched); i = i + #matched
    end
  end
  nl = true; i = n + 1; push("eof", "<eof>")
  return setmetatable({ T = TT, V = TV, n = nt }, { __index = function(_, k)
    if k > nt then k = nt end
    return { t = TT[k], v = TV[k], nl = TNL[k], pos = TPOS[k] }
  end })
end

-- ======================================================================
-- 1b. parser (AST as Lua tables)
-- ======================================================================
local BINPREC = {
  ["??"] = 1, ["||"] = 2, ["&&"] = 3, ["|"] = 4, ["^"] = 5, ["&"] = 6,
  ["=="] = 7, ["!="] = 7, ["==="] = 7, ["!=="] = 7,
  ["<"] = 8, [">"] = 8, ["<="] = 8, [">="] = 8, instanceof = 8, ["in"] = 8,
  ["<<"] = 9, [">>"] = 9, [">>>"] = 9, ["+"] = 10, ["-"] = 10, ["*"] = 11, ["/"] = 11, ["%"] = 11, ["**"] = 12,
}
local ASSIGN = { ["="] = true, ["+="] = true, ["-="] = true, ["*="] = true, ["/="] = true, ["%="] = true,
  ["**="] = true, ["|="] = true, ["&="] = true, ["^="] = true, ["&&="] = true, ["||="] = true, ["??="] = true }

local parse_program

local function Parser(toks)
  local P = { toks = toks, k = 1 }
  local TT, TV, NT = toks.T, toks.V, toks.n
  local IDS = {}      -- identifier nodes are immutable: one shared node per name
  local function ID(name)
    local n = IDS[name]
    if not n then n = { t = "id", name = name }; IDS[name] = n end
    return n
  end
  local function peek(o) return toks[P.k + (o or 0)] end
  local function nxt() local t = toks[P.k]; P.k = P.k + 1; return t end
  local function skip() P.k = P.k + 1 end
  local function nv() local v = TV[P.k]; P.k = P.k + 1; return v end
  local function is(v, o)
    local k = P.k + (o or 0); if k > NT then k = NT end
    local tt = TT[k]
    return (tt == "p" or tt == "id") and TV[k] == v
  end
  local function accept(v) if is(v) then P.k = P.k + 1; return true end return false end
  local function expect(v)
    local k = P.k
    if not ((TT[k] == "p" or TT[k] == "id") and TV[k] == v) then
      local t = toks[k]
      error(fmt("js: expected '%s' near byte %d, got '%s'", v, t.pos, tostring(t.v)))
    end
    P.k = k + 1
  end
  local function ident()
    local k = P.k
    if TT[k] ~= "id" then
      local t = toks[k]
      error(fmt("js: identifier expected near byte %d, got '%s'", t.pos, tostring(t.v)))
    end
    P.k = k + 1
    return TV[k]
  end
  local function semi() accept(";") end

  local expr, assign, stmt, block_body, pattern

  -- is the token at P.k the start of an arrow function?
  local function arrow_ahead()
    local t = peek()
    if t.t == "id" and is("=>", 1) then return true end
    if is("async") and (peek(1).t == "id" or is("(", 1)) then return false end
    if not is("(") then return false end
    local depth, j = 0, P.k
    while true do
      local ut, uv = TT[j], TV[j]
      if ut == "eof" or ut == nil then return false end
      if ut == "p" then
        if uv == "(" or uv == "[" or uv == "{" then depth = depth + 1
        elseif uv == ")" or uv == "]" or uv == "}" then
          depth = depth - 1
          if depth == 0 then return TT[j + 1] == "p" and TV[j + 1] == "=>" end
        end
      end
      j = j + 1
    end
  end

  local function params()
    expect("(")
    local ps = {}
    while not is(")") do
      local p = {}
      if accept("...") then p.rest = true end
      p.pat = pattern()
      if accept("=") then p.default = assign() end
      ps[#ps + 1] = p
      if not accept(",") then break end
    end
    expect(")")
    return ps
  end

  function pattern()
    if accept("[") then
      local items = {}
      while not is("]") do
        if is(",") then items[#items + 1] = false
        else
          local it = {}
          if accept("...") then it.rest = true end
          it.pat = pattern()
          if accept("=") then it.default = assign() end
          items[#items + 1] = it
        end
        if not accept(",") then break end
      end
      expect("]")
      return { t = "arrpat", items = items }
    elseif accept("{") then
      local props = {}
      while not is("}") do
        local key = ident()
        local it = { key = key, pat = ID(key) }
        if accept(":") then it.pat = pattern() end
        if accept("=") then it.default = assign() end
        props[#props + 1] = it
        if not accept(",") then break end
      end
      expect("}")
      return { t = "objpat", props = props }
    end
    return ID(ident())
  end

  local function func_rest(name, is_arrow)
    local ps = params()
    local body = { t = "block", body = block_body() }
    return { t = "func", name = name, params = ps, body = body, arrow = is_arrow }
  end

  local function arrow()
    local ps
    if peek().t == "id" and not is("(") then ps = { { pat = ID(ident()) } }
    else ps = params() end
    expect("=>")
    local body
    if is("{") then body = { t = "block", body = block_body() }
    else body = { t = "block", body = { { t = "return", arg = assign() } } } end
    return { t = "func", params = ps, body = body, arrow = true }
  end

  local function args()
    expect("(")
    local as = {}
    while not is(")") do
      if accept("...") then as[#as + 1] = { t = "spread", arg = assign() }
      else as[#as + 1] = assign() end
      if not accept(",") then break end
    end
    expect(")")
    return as
  end

  local primary
  function primary()
    local t = peek()
    if t.t == "num" or t.t == "str" then skip(); return t.v end   -- literals are raw values in the AST
    if t.t == "tmpl" then
      skip()
      local parts = {}
      for _, p in ipairs(t.v) do
        if type(p) == "string" then parts[#parts + 1] = p
        else
          local sub = Parser(lex(p.src))
          parts[#parts + 1] = sub.expr()
        end
      end
      return { t = "tmpl", parts = parts }
    end
    if t.t == "p" then
      if t.v == "(" then
        skip(); local e = expr(); expect(")"); return e
      elseif t.v == "[" then
        skip()
        local items = {}
        while not is("]") do
          if is(",") then items[#items + 1] = { t = "lit", v = nil, hole = true }
          elseif accept("...") then items[#items + 1] = { t = "spread", arg = assign() }
          else items[#items + 1] = assign() end
          if not accept(",") then break end
        end
        expect("]")
        return { t = "array", items = items }
      elseif t.v == "{" then
        skip()
        local props = {}
        while not is("}") do
          if accept("...") then props[#props + 1] = { spread = assign() }
          else
            local key, computed
            local kt = nxt()
            if kt.t == "p" and kt.v == "[" then computed = assign(); expect("]")
            elseif kt.t == "num" then key = M.tostr(kt.v)
            else key = kt.v end
            if is("(") then
              props[#props + 1] = { key = key, computed = computed, value = func_rest(key, false) }
            elseif accept(":") then
              props[#props + 1] = { key = key, computed = computed, value = assign() }
            else
              props[#props + 1] = { key = key, value = ID(key) }
            end
          end
          if not accept(",") then break end
        end
        expect("}")
        return { t = "object", props = props }
      end
    end
    if t.t == "id" then
      local v = t.v
      if v == "function" then
        skip(); accept("*")
        local name = (peek().t == "id" and not is("(")) and ident() or nil
        return func_rest(name, false)
      elseif v == "true" then skip(); return true
      elseif v == "false" then skip(); return false
      elseif v == "null" then skip(); return { t = "lit", v = NULL }
      elseif v == "undefined" then skip(); return { t = "lit", v = nil }
      elseif v == "this" then skip(); return { t = "this" }
      elseif v == "new" then
        skip()
        local callee = primary()
        while true do
          if accept(".") then callee = { t = "member", obj = callee, key = nv() }
          elseif is("[") then skip(); local k = expr(); expect("]"); callee = { t = "member", obj = callee, key = k }
          else break end
        end
        local as = is("(") and args() or {}
        return { t = "new", callee = callee, args = as }
      elseif v == "class" then
        error("js: class syntax is not supported by threejs-scene")
      end
      skip()
      return ID(v)
    end
    error(fmt("js: unexpected token '%s' near byte %d", tostring(t.v), t.pos))
  end

  local function postfix()
    local e = primary()
    while true do
      if is(".") then skip(); e = { t = "member", obj = e, key = nv() }
      elseif is("?.") then
        skip()
        if is("(") then e = { t = "call", callee = e, args = args(), opt = true }
        elseif is("[") then skip(); local k = expr(); expect("]"); e = { t = "member", obj = e, key = k, opt = true }
        else e = { t = "member", obj = e, key = nv(), opt = true } end
      elseif is("[") then skip(); local k = expr(); expect("]"); e = { t = "member", obj = e, key = k }
      elseif is("(") then e = { t = "call", callee = e, args = args() }
      elseif (is("++") or is("--")) and not toks[P.k].nl then
        local op = nv(); e = { t = "update", op = op, arg = e, prefix = false }
      else break end
    end
    return e
  end

  local function unary()
    local tt, tv = TT[P.k], TV[P.k]
    if tt == "p" and (tv == "!" or tv == "-" or tv == "+" or tv == "~") then
      skip(); return { t = "unary", op = tv, arg = unary() }
    end
    if tt == "p" and (tv == "++" or tv == "--") then
      skip(); return { t = "update", op = tv, arg = unary(), prefix = true }
    end
    if tt == "id" and (tv == "typeof" or tv == "void" or tv == "delete") then
      skip(); return { t = "unary", op = tv, arg = unary() }
    end
    return postfix()
  end

  local function binary(minp)
    local left = unary()
    while true do
      local tt = TT[P.k]
      local op = (tt == "p" or tt == "id") and TV[P.k] or nil
      local p = op and BINPREC[op]
      if not p or p < minp then break end
      skip()
      local right = (op == "**") and binary(p) or binary(p + 1)
      if op == "&&" or op == "||" or op == "??" then left = { t = "logic", op = op, a = left, b = right }
      else left = { t = "bin", op = op, a = left, b = right } end
    end
    return left
  end

  local function cond()
    local c = binary(1)
    if accept("?") then
      local a = assign(); expect(":"); local b = assign()
      return { t = "cond", c = c, a = a, b = b }
    end
    return c
  end

  function assign()
    if arrow_ahead() then return arrow() end
    local left = cond()
    local tt, tv = TT[P.k], TV[P.k]
    if tt == "p" and ASSIGN[tv] then
      skip()
      return { t = "assign", op = tv, target = left, value = assign() }
    end
    return left
  end

  function expr()
    local e = assign()
    if is(",") then
      local list = { e }
      while accept(",") do list[#list + 1] = assign() end
      return { t = "seq", list = list }
    end
    return e
  end

  local function var_decl(kind)
    local decls = {}
    repeat
      local pat = pattern()
      local init
      if accept("=") then init = assign() end
      decls[#decls + 1] = { pat = pat, init = init }
    until not accept(",")
    return { t = "var", kind = kind, decls = decls }
  end

  function block_body()
    expect("{")
    local body = {}
    while not is("}") do body[#body + 1] = stmt() end
    expect("}")
    return body
  end

  function stmt()
    local t = peek()
    if t.t == "p" then
      if t.v == "{" then return { t = "block", body = block_body() } end
      if t.v == ";" then skip(); return { t = "empty" } end
    end
    if t.t == "id" then
      local v = t.v
      if v == "import" and not is("(", 1) then
        skip()
        local node = { t = "import", names = {} }
        if peek().t == "str" then node.from = nv(); semi(); return node end
        if accept("*") then expect("as"); node.ns = ident()
        elseif is("{") then
          skip()
          while not is("}") do
            local imp = nv(); local loc = imp
            if accept("as") then loc = ident() end
            node.names[#node.names + 1] = { imp, loc }
            if not accept(",") then break end
          end
          expect("}")
        else
          node.default = ident()
          if accept(",") then
            if accept("*") then expect("as"); node.ns = ident()
            else
              expect("{")
              while not is("}") do
                local imp = nv(); local loc = imp
                if accept("as") then loc = ident() end
                node.names[#node.names + 1] = { imp, loc }
                if not accept(",") then break end
              end
              expect("}")
            end
          end
        end
        expect("from"); node.from = nv(); semi()
        return node
      elseif v == "export" then
        skip()
        if accept("default") then
          if is("function") then
            skip(); accept("*")
            local name = (peek().t == "id" and not is("(")) and ident() or "default"
            local f = func_rest(name, false)
            return { t = "fundecl", name = name, fn = f, export = "default" }
          end
          local e = assign(); semi()
          return { t = "exportdefault", value = e }
        end
        if is("{") then
          skip()
          local names = {}
          while not is("}") do
            local loc = ident(); local ex = loc
            if accept("as") then ex = nv() end
            names[#names + 1] = { loc, ex }
            if not accept(",") then break end
          end
          expect("}")
          if accept("from") then nxt() end
          semi()
          return { t = "exportlist", names = names }
        end
        local s = stmt(); s.export = true; return s
      elseif v == "async" and is("function", 1) then
        skip(); return stmt()
      elseif v == "function" then
        skip(); accept("*")
        local name = ident()
        return { t = "fundecl", name = name, fn = func_rest(name, false) }
      elseif v == "const" or v == "let" or v == "var" then
        skip(); local d = var_decl(v); semi(); return d
      elseif v == "if" then
        skip(); expect("("); local c = expr(); expect(")")
        local a = stmt(); local b
        if accept("else") then b = stmt() end
        return { t = "if", c = c, a = a, b = b }
      elseif v == "for" then
        skip(); expect("(")
        local init
        if is("const") or is("let") or is("var") then
          local kind = nv()
          local save = P.k
          local pat = pattern()
          if is("of") or is("in") then
            local mode = nv(); local it = expr(); expect(")")
            return { t = mode == "of" and "forof" or "forin", kind = kind, pat = pat, iter = it, body = stmt() }
          end
          P.k = save
          init = var_decl(kind)
        elseif not is(";") then
          init = { t = "expr", e = expr() }
        end
        expect(";")
        local c = (not is(";")) and expr() or nil
        expect(";")
        local u = (not is(")")) and expr() or nil
        expect(")")
        return { t = "for", init = init, c = c, u = u, body = stmt() }
      elseif v == "while" then
        skip(); expect("("); local c = expr(); expect(")")
        return { t = "while", c = c, body = stmt() }
      elseif v == "do" then
        skip(); local body = stmt(); expect("while"); expect("("); local c = expr(); expect(")"); semi()
        return { t = "dowhile", c = c, body = body }
      elseif v == "return" then
        skip()
        local arg
        if not is(";") and not is("}") and not peek().nl then arg = expr() end
        semi()
        return { t = "return", arg = arg }
      elseif v == "break" then skip(); semi(); return { t = "break" }
      elseif v == "continue" then skip(); semi(); return { t = "continue" }
      elseif v == "throw" then skip(); local e = expr(); semi(); return { t = "throw", arg = e }
      elseif v == "switch" then
        skip(); expect("("); local d = expr(); expect(")"); expect("{")
        local cases = {}
        while not is("}") do
          local cs = {}
          if accept("default") then cs.default = true else expect("case"); cs.test = expr() end
          expect(":")
          cs.body = {}
          while not is("case") and not is("default") and not is("}") do cs.body[#cs.body + 1] = stmt() end
          cases[#cases + 1] = cs
        end
        expect("}")
        return { t = "switch", d = d, cases = cases }
      elseif v == "try" then
        skip()
        local body = { t = "block", body = block_body() }
        local handler, param, fin
        if accept("catch") then
          if accept("(") then param = pattern(); expect(")") end
          handler = { t = "block", body = block_body() }
        end
        if accept("finally") then fin = { t = "block", body = block_body() } end
        return { t = "try", body = body, param = param, handler = handler, fin = fin }
      end
    end
    local e = expr(); semi()
    return { t = "expr", e = e }
  end

  P.expr = expr
  P.program = function()
    local body = {}
    while peek().t ~= "eof" do body[#body + 1] = stmt() end
    return body
  end
  return P
end

function parse_program(src) return Parser(lex(src)).program() end
M.parse = parse_program

-- ======================================================================
-- 1c. interpreter
-- ======================================================================
-- Values: numbers (Lua floats), strings, booleans, nil (undefined), NULL,
-- arrays {__k="arr", n=, [0..n-1]}, objects {__k="obj", p={}},
-- JS functions {__k="fn"}, native functions (Lua functions f(this, args)),
-- native objects {cls=C, ...fields} (no __k: one hash slot less per object), classes {__k="cls"}.

local function is_int(v) return v == floor(v) and abs(v) < 1e21 end
function M.tostr(v)
  local tv = type(v)
  if tv == "string" then return v end
  if tv == "number" then
    if v ~= v then return "NaN" end
    if v == math.huge then return "Infinity" end
    if v == -math.huge then return "-Infinity" end
    if is_int(v) then return fmt("%d", v) end
    for p = 1, 17 do
      local s = fmt("%." .. p .. "g", v)
      if tonumber(s) == v then return s end
    end
    return fmt("%.17g", v)
  end
  if v == nil or v == UNDEF then return "undefined" end
  if v == NULL then return "null" end
  if tv == "boolean" then return tostring(v) end
  if tv == "table" and v.__k == "arr" then
    local parts = {}
    for i = 0, v.n - 1 do
      local x = v[i]; parts[#parts + 1] = (x == nil or x == NULL) and "" or M.tostr(x)
    end
    return concat(parts, ",")
  end
  if tv == "table" and rawget(v, "cls") and v.cls.tostr then return v.cls.tostr(v) end
  if tv == "table" and (v.__k == "fn" or tv == "function") then return "function" end
  return "[object Object]"
end
local tostr = M.tostr

local function truthy(v)
  if v == nil or v == false or v == NULL or v == UNDEF then return false end
  if v == 0 or v == "" then return false end
  if type(v) == "number" and v ~= v then return false end
  return true
end

local function tonum(v)
  local tv = type(v)
  if tv == "number" then return v end
  if tv == "boolean" then return v and 1.0 or 0.0 end
  if v == NULL then return 0.0 end
  if tv == "string" then
    local s = v:match("^%s*(.-)%s*$")
    if s == "" then return 0.0 end
    local x = tonumber(s); return x and (x + 0.0) or (0 / 0)
  end
  return 0 / 0
end

local function new_arr(list, n)
  local a = { __k = "arr", n = 0 }
  if list then
    n = n or #list
    for i = 1, n do a[i - 1] = list[i] end
    a.n = n
  end
  return a
end
local function new_obj() return { __k = "obj", p = {}, keys = {} } end
local function obj_set(o, k, v)
  if o.p[k] == nil then
    o.kset = o.kset or {}
    if not o.kset[k] then o.kset[k] = true; o.keys[#o.keys + 1] = k end
  end
  o.p[k] = v
end
M.new_arr, M.new_obj = new_arr, new_obj

local function jstype(v)
  local tv = type(v)
  if v == nil or v == UNDEF then return "undefined" end
  if tv == "number" then return "number" end
  if tv == "string" then return "string" end
  if tv == "boolean" then return "boolean" end
  if tv == "function" then return "function" end
  if tv == "table" and (v.__k == "fn" or v.__k == "cls") then return "function" end
  return "object"
end

-- property access ---------------------------------------------------------
local STRPROTO, ARRPROTO, NUMPROTO, FNPROTO = {}, {}, {}, {}
local call

local function getprop(o, k)
  local to = type(o)
  if to == "table" then
    local kind = o.__k or (rawget(o, "cls") and "nat")
    if kind == "nat" then
      local v = rawget(o, k)
      if v ~= nil then return v end
      local cls = o.cls
      if cls.get then
        local found, gv = cls.get(o, k)
        if found then return gv end
      end
      local c = cls
      while c do
        local m = c.m and c.m[k]
        if m ~= nil then return m end
        c = c.super
      end
      return nil
    elseif kind == "arr" then
      if type(k) == "number" then return o[k] end
      if k == "length" then return o.n + 0.0 end
      local n = tonumber(k)
      if n then return o[n] end
      return ARRPROTO[k]
    elseif kind == "obj" then
      if type(k) == "number" then k = tostr(k) end
      local v = o.p[k]
      if v ~= nil then return v end
      if k == "hasOwnProperty" then
        return function(this, a) return this.p[tostr(a[1])] ~= nil end
      end
      return nil
    elseif kind == "fn" or kind == "cls" then
      if o.statics and o.statics[k] ~= nil then return o.statics[k] end
      if kind == "fn" and k == "prototype" then
        o.prototype = o.prototype or new_obj(); return o.prototype
      end
      return FNPROTO[k]
    elseif kind == "ns" then
      return o.p[k]
    end
    if o == NULL then error("js: cannot read property '" .. tostr(k) .. "' of null") end
  elseif to == "string" then
    if k == "length" then return #o + 0.0 end
    if type(k) == "number" then local c = o:sub(k + 1, k + 1); return c ~= "" and c or nil end
    return STRPROTO[k]
  elseif to == "number" then
    return NUMPROTO[k]
  elseif to == "function" then
    return FNPROTO[k]
  elseif o == nil then
    error("js: cannot read property '" .. tostr(k) .. "' of undefined")
  end
  return nil
end
M.getprop = getprop

local function setprop(o, k, v)
  if type(o) ~= "table" or o == NULL then error("js: cannot set property '" .. tostr(k) .. "' on " .. tostr(o)) end
  local kind = o.__k or (rawget(o, "cls") and "nat")
  if kind == "nat" then
    local cls = o.cls
    if cls.set and cls.set(o, k, v) then return end
    rawset(o, k, v)
  elseif kind == "arr" then
    if k == "length" then
      local n = floor(tonum(v))
      for i = n, o.n - 1 do o[i] = nil end
      o.n = n; return
    end
    local i = type(k) == "number" and k or tonumber(k)
    if i then
      i = floor(i); o[i] = v
      if i >= o.n then o.n = i + 1 end
    else rawset(o, k, v) end
  elseif kind == "obj" then
    obj_set(o, type(k) == "number" and tostr(k) or k, v)
  elseif kind == "fn" or kind == "cls" then
    o.statics = o.statics or {}; o.statics[k] = v
  else
    rawset(o, k, v)
  end
end
M.setprop = setprop

-- environments ------------------------------------------------------------
local function new_env(parent, thisv)
  return { v = {}, parent = parent, this = thisv or (parent and parent.this) }
end
local function lookup(env, name)
  local e = env
  while e do
    local v = e.v[name]
    if v ~= nil then
      if v == UNDEF then return nil end
      return v
    end
    e = e.parent
  end
  error("js: " .. name .. " is not defined")
end
local function assign_var(env, name, val)
  local e = env
  while e do
    if e.v[name] ~= nil then e.v[name] = (val == nil) and UNDEF or val; return end
    e = e.parent
  end
  error("js: assignment to undeclared variable " .. name)
end
local function declare(env, name, val) env.v[name] = (val == nil) and UNDEF or val end

local eval, exec, exec_block
local function tt(n) return type(n) == "table" and n.t end   -- AST node type (literals are raw values)

local function bind_pattern(env, pat, val, decl)
  local t = pat.t
  if t == "id" then
    if decl then declare(env, pat.name, val) else assign_var(env, pat.name, val) end
  elseif t == "arrpat" then
    for i, it in ipairs(pat.items) do
      if it then
        local v
        if it.rest then
          local rest = new_arr()
          if val then for j = i - 1, val.n - 1 do rest[rest.n] = val[j]; rest.n = rest.n + 1 end end
          v = rest
        else
          v = val and getprop(val, (i - 1) + 0.0)
        end
        if v == nil and it.default then v = eval(it.default, env) end
        bind_pattern(env, it.pat, v, decl)
      end
    end
  elseif t == "objpat" then
    for _, it in ipairs(pat.props) do
      local v = getprop(val, it.key)
      if v == nil and it.default then v = eval(it.default, env) end
      bind_pattern(env, it.pat, v, decl)
    end
  elseif t == "member" then
    local o = eval(pat.obj, env)
    setprop(o, eval(pat.key, env), val)
  else
    error("js: invalid assignment target")
  end
end

local function make_fn(node, env)
  return { __k = "fn", node = node, env = env, name = node.name }
end

local SIG_RET, SIG_BRK, SIG_CONT = 1, 2, 3

function call(f, thisv, args, newtarget)
  local tf = type(f)
  if tf == "function" then return f(thisv, args) end
  if tf == "table" then
    if f.__k == "fn" then
      local node = f.node
      local env = new_env(f.env, node.arrow and f.env.this or thisv)
      if not node.arrow then
        local argsarr = new_arr(); for i = 1, args.n or #args do argsarr[i - 1] = args[i] end
        argsarr.n = args.n or #args
        env.v.arguments = argsarr
      end
      for i, p in ipairs(node.params) do
        local v
        if p.rest then
          v = new_arr()
          for j = i, (args.n or #args) do v[v.n] = args[j]; v.n = v.n + 1 end
        else
          v = args[i]
          if v == nil and p.default then v = eval(p.default, env) end
        end
        bind_pattern(env, p.pat, v, true)
      end
      local sig, val = exec_block(node.body.body, env)
      if sig == SIG_RET then return val end
      return nil
    elseif f.__k == "cls" then
      return f.new(args)
    end
  end
  error("js: " .. tostr(f) .. " is not a function")
end
M.call = call

local function eval_args(list, env)
  local out, n = {}, 0
  for _, a in ipairs(list) do
    if tt(a) == "spread" then
      local arr = eval(a.arg, env)
      for i = 0, arr.n - 1 do n = n + 1; out[n] = arr[i] end
    else
      n = n + 1; out[n] = eval(a, env)
    end
  end
  out.n = n
  return out
end

local function strict_eq(a, b)
  if a == UNDEF then a = nil end
  if b == UNDEF then b = nil end
  return a == b
end
local function loose_eq(a, b)
  if (a == nil or a == NULL) and (b == nil or b == NULL) then return true end
  local ta, tb = type(a), type(b)
  if ta == tb then return a == b end
  if (ta == "number" or ta == "string" or ta == "boolean") and (tb == "number" or tb == "string" or tb == "boolean") then
    return tonum(a) == tonum(b)
  end
  return false
end

local function to_int32(x)
  x = tonum(x)
  if x ~= x or x == math.huge or x == -math.huge then return 0 end
  x = (x >= 0) and floor(x) or -floor(-x)
  x = math.fmod(x, 4294967296.0)
  if x >= 2147483648 then x = x - 4294967296 elseif x < -2147483648 then x = x + 4294967296 end
  return math.tointeger(x)
end

local function add(a, b)
  if type(a) == "number" and type(b) == "number" then return a + b end
  if type(a) == "string" or type(b) == "string" or (type(a) == "table" and a ~= NULL) or (type(b) == "table" and b ~= NULL) then
    return tostr(a) .. tostr(b)
  end
  return tonum(a) + tonum(b)
end

local function jsmod(a, b)
  a, b = tonum(a), tonum(b)
  if b == 0 then return 0 / 0 end
  return math.fmod(a, b)
end

local function instanceof(o, c)
  if type(o) ~= "table" then return false end
  if rawget(o, "cls") and type(c) == "table" and c.__k == "cls" then
    local k = o.cls
    while k do if k == c.def then return true end; k = k.super end
    return false
  end
  if o.__k == "arr" then return c == M._Array end
  if o.__k == "obj" and o.ctor then return o.ctor == c end
  return false
end

local BIN = {
  ["+"] = add,
  ["-"] = function(a, b) return tonum(a) - tonum(b) end,
  ["*"] = function(a, b) return tonum(a) * tonum(b) end,
  ["/"] = function(a, b) return tonum(a) / tonum(b) end,
  ["%"] = jsmod,
  ["**"] = function(a, b) return tonum(a) ^ tonum(b) end,
  ["==="] = strict_eq,
  ["!=="] = function(a, b) return not strict_eq(a, b) end,
  ["=="] = loose_eq,
  ["!="] = function(a, b) return not loose_eq(a, b) end,
  ["<"] = function(a, b) if type(a) == "string" and type(b) == "string" then return a < b end return tonum(a) < tonum(b) end,
  [">"] = function(a, b) if type(a) == "string" and type(b) == "string" then return a > b end return tonum(a) > tonum(b) end,
  ["<="] = function(a, b) if type(a) == "string" and type(b) == "string" then return a <= b end return tonum(a) <= tonum(b) end,
  [">="] = function(a, b) if type(a) == "string" and type(b) == "string" then return a >= b end return tonum(a) >= tonum(b) end,
  ["|"] = function(a, b) return (to_int32(to_int32(a) | to_int32(b))) + 0.0 end,
  ["&"] = function(a, b) return (to_int32(to_int32(a) & to_int32(b))) + 0.0 end,
  ["^"] = function(a, b) return (to_int32(to_int32(a) ~ to_int32(b))) + 0.0 end,
  ["<<"] = function(a, b) return to_int32((to_int32(a) << (to_int32(b) & 31)) & 0xffffffff) + 0.0 end,
  [">>"] = function(a, b) return (to_int32(a) >> (to_int32(b) & 31) | (to_int32(a) < 0 and ~(0xffffffff >> (to_int32(b) & 31)) or 0)) + 0.0 end,
  [">>>"] = function(a, b) return ((to_int32(a) & 0xffffffff) >> (to_int32(b) & 31)) + 0.0 end,
  instanceof = instanceof,
  ["in"] = function(a, b) return getprop(b, a) ~= nil end,
}

local EV = {}
function eval(node, env)
  if type(node) ~= "table" then return node end     -- number / string / boolean literal
  return EV[node.t](node, env)
end

EV.lit = function(n) return n.v end
EV.id = function(n, env) return lookup(env, n.name) end
EV.this = function(_, env) return env.this end
EV.tmpl = function(n, env)
  local out = {}
  for i, p in ipairs(n.parts) do out[i] = type(p) == "string" and p or tostr(eval(p, env)) end
  return concat(out)
end
EV.array = function(n, env)
  local a = new_arr()
  for _, it in ipairs(n.items) do
    if tt(it) == "spread" then
      local s = eval(it.arg, env)
      for i = 0, s.n - 1 do a[a.n] = s[i]; a.n = a.n + 1 end
    else
      a[a.n] = eval(it, env); a.n = a.n + 1
    end
  end
  return a
end
EV.object = function(n, env)
  local o = new_obj()
  for _, pr in ipairs(n.props) do
    if pr.spread then
      local s = eval(pr.spread, env)
      if type(s) == "table" and s.__k == "obj" then for _, k in ipairs(s.keys) do obj_set(o, k, s.p[k]) end end
    else
      local k = pr.computed and tostr(eval(pr.computed, env)) or pr.key
      obj_set(o, k, eval(pr.value, env))
    end
  end
  return o
end
EV.func = function(n, env) return make_fn(n, env) end
EV.member = function(n, env)
  local o = eval(n.obj, env)
  if n.opt and (o == nil or o == NULL) then return nil end
  return getprop(o, eval(n.key, env))
end
EV.call = function(n, env)
  local callee = n.callee
  local f, thisv
  if tt(callee) == "member" then
    thisv = eval(callee.obj, env)
    if callee.opt and (thisv == nil or thisv == NULL) then return nil end
    local k = eval(callee.key, env)
    f = getprop(thisv, k)
    if f == nil then
      if n.opt then return nil end
      error("js: " .. tostr(k) .. " is not a function (on " .. (type(thisv) == "table" and thisv.cls and thisv.cls.name or jstype(thisv)) .. ")")
    end
  else
    f = eval(callee, env)
    if f == nil and n.opt then return nil end
  end
  return call(f, thisv, eval_args(n.args, env))
end
EV.new = function(n, env)
  local c = eval(n.callee, env)
  local args = eval_args(n.args, env)
  if type(c) == "table" and c.__k == "cls" then return c.new(args) end
  if type(c) == "table" and c.__k == "fn" then
    local o = new_obj(); o.ctor = c
    local r = call(c, o, args)
    if type(r) == "table" and r ~= NULL then return r end
    return o
  end
  error("js: " .. tostr(c) .. " is not a constructor")
end
EV.unary = function(n, env)
  local op = n.op
  if op == "typeof" then
    if tt(n.arg) == "id" then
      local ok, v = pcall(lookup, env, n.arg.name)
      if not ok then return "undefined" end
      return jstype(v)
    end
    return jstype(eval(n.arg, env))
  end
  local v = eval(n.arg, env)
  if op == "!" then return not truthy(v) end
  if op == "-" then return -tonum(v) end
  if op == "+" then return tonum(v) end
  if op == "~" then return (~to_int32(v)) + 0.0 end
  if op == "void" then return nil end
  if op == "delete" then return true end
end
local function ref_get(target, env)
  if tt(target) == "id" then return lookup(env, target.name) end
  return getprop(eval(target.obj, env), eval(target.key, env))
end
EV.update = function(n, env)
  local target = n.arg
  local o, k
  local old
  if tt(target) == "id" then old = tonum(lookup(env, target.name))
  else o = eval(target.obj, env); k = eval(target.key, env); old = tonum(getprop(o, k)) end
  local new = (n.op == "++") and old + 1 or old - 1
  if tt(target) == "id" then assign_var(env, target.name, new) else setprop(o, k, new) end
  return n.prefix and new or old
end
EV.bin = function(n, env)
  return BIN[n.op](eval(n.a, env), eval(n.b, env))
end
EV.logic = function(n, env)
  local a = eval(n.a, env)
  if n.op == "&&" then if not truthy(a) then return a end return eval(n.b, env) end
  if n.op == "||" then if truthy(a) then return a end return eval(n.b, env) end
  if a ~= nil and a ~= NULL then return a end
  return eval(n.b, env)
end
EV.cond = function(n, env)
  if truthy(eval(n.c, env)) then return eval(n.a, env) end
  return eval(n.b, env)
end
EV.seq = function(n, env)
  local v
  for _, e in ipairs(n.list) do v = eval(e, env) end
  return v
end
EV.spread = function() error("js: unexpected spread") end
EV.assign = function(n, env)
  local op, target = n.op, n.target
  if op == "=" then
    local v = eval(n.value, env)
    if tt(target) == "id" then assign_var(env, target.name, v)
    elseif tt(target) == "member" then setprop(eval(target.obj, env), eval(target.key, env), v)
    else bind_pattern(env, target, v, false) end
    return v
  end
  local o, k, old
  if tt(target) == "id" then old = lookup(env, target.name)
  else o = eval(target.obj, env); k = eval(target.key, env); old = getprop(o, k) end
  local v
  if op == "&&=" then if not truthy(old) then return old end v = eval(n.value, env)
  elseif op == "||=" then if truthy(old) then return old end v = eval(n.value, env)
  elseif op == "??=" then if old ~= nil and old ~= NULL then return old end v = eval(n.value, env)
  else v = BIN[op:sub(1, -2)](old, eval(n.value, env)) end
  if tt(target) == "id" then assign_var(env, target.name, v) else setprop(o, k, v) end
  return v
end
-- patterns used as expressions (never evaluated directly)
EV.arrpat = function() error("js: pattern in expression") end
EV.objpat = EV.arrpat

-- statements ----------------------------------------------------------------
local EX = {}
local function hoist(body, env)
  for _, s in ipairs(body) do
    if s.t == "fundecl" then declare(env, s.name, make_fn(s.fn, env)) end
  end
end
function exec_block(body, env)
  hoist(body, env)
  for i = 1, #body do
    local s = body[i]
    local sig, val = EX[s.t](s, env)
    if sig then return sig, val end
  end
end
function exec(s, env) return EX[s.t](s, env) end

EX.empty = function() end
EX.expr = function(s, env) eval(s.e, env) end
EX.fundecl = function() end    -- hoisted
EX.var = function(s, env)
  for _, d in ipairs(s.decls) do
    local v = d.init and eval(d.init, env) or nil
    bind_pattern(env, d.pat, v, true)
  end
end
EX.block = function(s, env) return exec_block(s.body, new_env(env)) end
EX["if"] = function(s, env)
  if truthy(eval(s.c, env)) then return exec(s.a, env)
  elseif s.b then return exec(s.b, env) end
end
local function loop_body(s, env)
  local sig, val = exec(s.body, env)
  if sig == SIG_BRK then return "stop" end
  if sig == SIG_RET then return "ret", val end
end
EX["for"] = function(s, env)
  local lenv = new_env(env)
  if s.init then exec(s.init, lenv) end
  local perit = s.init and s.init.t == "var" and s.init.kind ~= "var"
  while true do
    if s.c and not truthy(eval(s.c, lenv)) then break end
    local benv = lenv
    if perit then   -- fresh binding per iteration (closures capture the value)
      benv = new_env(lenv)
      for k, v in pairs(lenv.v) do benv.v[k] = v end
    end
    local r, val = loop_body(s, benv)
    if perit then for k in pairs(lenv.v) do lenv.v[k] = benv.v[k] end end
    if r == "stop" then break end
    if r == "ret" then return SIG_RET, val end
    if s.u then eval(s.u, lenv) end
  end
end
EX.forof = function(s, env)
  local it = eval(s.iter, env)
  local list = {}
  if type(it) == "string" then for i = 1, #it do list[i] = it:sub(i, i) end
  elseif type(it) == "table" and it.__k == "arr" then for i = 0, it.n - 1 do list[i + 1] = it[i] end; list.n = it.n
  elseif type(it) == "table" and rawget(it, "cls") and it.cls.iter then list = it.cls.iter(it)
  else error("js: value is not iterable") end
  for i = 1, list.n or #list do
    local benv = new_env(env)
    bind_pattern(benv, s.pat, list[i], true)
    local r, val = loop_body(s, benv)
    if r == "stop" then break end
    if r == "ret" then return SIG_RET, val end
  end
end
EX.forin = function(s, env)
  local o = eval(s.iter, env)
  local keys = {}
  if type(o) == "table" and o.__k == "obj" then for _, k in ipairs(o.keys) do if o.p[k] ~= nil then keys[#keys + 1] = k end end
  elseif type(o) == "table" and o.__k == "arr" then for i = 0, o.n - 1 do keys[#keys + 1] = tostr(i + 0.0) end end
  for _, k in ipairs(keys) do
    local benv = new_env(env)
    bind_pattern(benv, s.pat, k, true)
    local r, val = loop_body(s, benv)
    if r == "stop" then break end
    if r == "ret" then return SIG_RET, val end
  end
end
EX["while"] = function(s, env)
  while truthy(eval(s.c, env)) do
    local r, val = loop_body(s, env)
    if r == "stop" then break end
    if r == "ret" then return SIG_RET, val end
  end
end
EX.dowhile = function(s, env)
  repeat
    local r, val = loop_body(s, env)
    if r == "stop" then break end
    if r == "ret" then return SIG_RET, val end
  until not truthy(eval(s.c, env))
end
EX["return"] = function(s, env) return SIG_RET, s.arg and eval(s.arg, env) or nil end
EX["break"] = function() return SIG_BRK end
EX["continue"] = function() return SIG_CONT end
EX.throw = function(s, env) error("js: thrown " .. tostr(eval(s.arg, env))) end
EX.switch = function(s, env)
  local d = eval(s.d, env)
  local senv = new_env(env)
  local matched = false
  for pass = 1, 2 do
    for _, cs in ipairs(s.cases) do
      if not matched then
        if pass == 1 and cs.test and strict_eq(eval(cs.test, senv), d) then matched = true end
        if pass == 2 and cs.default then matched = true end
      end
      if matched then
        for _, st in ipairs(cs.body) do
          local sig, val = exec(st, senv)
          if sig == SIG_BRK then return end
          if sig then return sig, val end
        end
      end
    end
    if matched then return end
  end
end
EX.try = function(s, env)
  local ok, sig, val = pcall(exec, s.body, env)
  if not ok and s.handler then
    local henv = new_env(env)
    if s.param then bind_pattern(henv, s.param, tostring(sig), true) end
    sig, val = exec(s.handler, henv)
  elseif not ok and not s.fin then error(sig, 0) end
  if s.fin then
    local fs, fv = exec(s.fin, env)
    if fs then return fs, fv end
  end
  return sig, val
end
EX.import = function() end   -- bound before execution
EX.exportdefault = function(s, env) env.exports.default = eval(s.value, env) end
EX.exportlist = function(s, env)
  for _, nm in ipairs(s.names) do env.exports[nm[2]] = lookup(env, nm[1]) end
end

-- ----------------------------------------------------------------------
-- JS builtins: Math, Number, Array, Object, String/Array prototypes
-- ----------------------------------------------------------------------
local function nf(f) return f end   -- native function marker (plain Lua function(this, args))
local function argn(a, i, d) local v = a[i]; if v == nil then return d end; return tonum(v) end

local rng_state = 12345
local JSMath = { __k = "ns", p = {
  PI = math.pi, E = math.exp(1), LN2 = math.log(2), LN10 = math.log(10), SQRT2 = sqrt(2), SQRT1_2 = sqrt(0.5),
  LOG2E = 1 / math.log(2), LOG10E = 1 / math.log(10),
} }
local function m1(f) return function(_, a) return f(tonum(a[1])) end end
local MP = JSMath.p
MP.sin, MP.cos, MP.tan = m1(math.sin), m1(math.cos), m1(math.tan)
MP.asin, MP.acos = m1(math.asin), m1(math.acos)
MP.atan = m1(function(x) return math.atan(x) end)
MP.atan2 = function(_, a) return math.atan(tonum(a[1]), tonum(a[2])) end
MP.sqrt = m1(function(x) if x < 0 then return 0 / 0 end return sqrt(x) end)
MP.cbrt = m1(function(x) if x < 0 then return -((-x) ^ (1 / 3)) end return x ^ (1 / 3) end)
MP.abs = m1(math.abs)
MP.floor = m1(function(x) if x ~= x or x == math.huge or x == -math.huge then return x end return floor(x) + 0.0 end)
MP.ceil = m1(function(x) if x ~= x or x == math.huge or x == -math.huge then return x end return math.ceil(x) + 0.0 end)
MP.round = m1(function(x) if x ~= x or x == math.huge or x == -math.huge then return x end return floor(x + 0.5) + 0.0 end)
MP.trunc = m1(function(x) if x ~= x or x == math.huge or x == -math.huge then return x end if x < 0 then return -floor(-x) + 0.0 end return floor(x) + 0.0 end)
MP.sign = m1(function(x) if x > 0 then return 1.0 elseif x < 0 then return -1.0 end return x end)
MP.exp, MP.log = m1(math.exp), m1(function(x) return math.log(x) end)
MP.log2 = m1(function(x) return math.log(x, 2) end)
MP.log10 = m1(function(x) return math.log(x, 10) end)
MP.pow = function(_, a) return tonum(a[1]) ^ tonum(a[2]) end
MP.hypot = function(_, a) local s = 0; for i = 1, a.n or #a do local x = tonum(a[i]); s = s + x * x end return sqrt(s) end
MP.min = function(_, a)
  local r = math.huge
  for i = 1, a.n or #a do local x = tonum(a[i]); if x ~= x then return x end if x < r then r = x end end
  return r
end
MP.max = function(_, a)
  local r = -math.huge
  for i = 1, a.n or #a do local x = tonum(a[i]); if x ~= x then return x end if x > r then r = x end end
  return r
end
MP.random = function()   -- deterministic LCG: scenes that use randomness are not reproducible anyway
  rng_state = (rng_state * 1103515245 + 12345) % 2147483648
  return rng_state / 2147483648
end

local function arr_items(a) local t = {}; for i = 0, a.n - 1 do t[i + 1] = a[i] end; return t end

ARRPROTO.push = function(a, args) for i = 1, args.n or #args do a[a.n] = args[i]; a.n = a.n + 1 end return a.n + 0.0 end
ARRPROTO.pop = function(a) if a.n == 0 then return nil end a.n = a.n - 1; local v = a[a.n]; a[a.n] = nil; return v end
ARRPROTO.shift = function(a)
  if a.n == 0 then return nil end
  local v = a[0]
  for i = 1, a.n - 1 do a[i - 1] = a[i] end
  a[a.n - 1] = nil; a.n = a.n - 1; return v
end
ARRPROTO.unshift = function(a, args)
  local k = args.n or #args
  for i = a.n - 1, 0, -1 do a[i + k] = a[i] end
  for i = 1, k do a[i - 1] = args[i] end
  a.n = a.n + k; return a.n + 0.0
end
ARRPROTO.forEach = function(a, args)
  local f = args[1]
  for i = 0, a.n - 1 do call(f, nil, { a[i], i + 0.0, a, n = 3 }) end
end
ARRPROTO.map = function(a, args)
  local f, r = args[1], new_arr()
  for i = 0, a.n - 1 do r[i] = call(f, nil, { a[i], i + 0.0, a, n = 3 }) end
  r.n = a.n; return r
end
ARRPROTO.filter = function(a, args)
  local f, r = args[1], new_arr()
  for i = 0, a.n - 1 do if truthy(call(f, nil, { a[i], i + 0.0, a, n = 3 })) then r[r.n] = a[i]; r.n = r.n + 1 end end
  return r
end
ARRPROTO.find = function(a, args)
  for i = 0, a.n - 1 do if truthy(call(args[1], nil, { a[i], i + 0.0, a, n = 3 })) then return a[i] end end
end
ARRPROTO.findIndex = function(a, args)
  for i = 0, a.n - 1 do if truthy(call(args[1], nil, { a[i], i + 0.0, a, n = 3 })) then return i + 0.0 end end
  return -1.0
end
ARRPROTO.some = function(a, args)
  for i = 0, a.n - 1 do if truthy(call(args[1], nil, { a[i], i + 0.0, a, n = 3 })) then return true end end
  return false
end
ARRPROTO.every = function(a, args)
  for i = 0, a.n - 1 do if not truthy(call(args[1], nil, { a[i], i + 0.0, a, n = 3 })) then return false end end
  return true
end
ARRPROTO.reduce = function(a, args)
  local f, acc, s = args[1], args[2], 0
  if (args.n or #args) < 2 then acc = a[0]; s = 1 end
  for i = s, a.n - 1 do acc = call(f, nil, { acc, a[i], i + 0.0, a, n = 4 }) end
  return acc
end
ARRPROTO.join = function(a, args)
  local sep = args[1] == nil and "," or tostr(args[1])
  local t = {}
  for i = 0, a.n - 1 do local x = a[i]; t[i + 1] = (x == nil or x == NULL) and "" or tostr(x) end
  return concat(t, sep)
end
ARRPROTO.indexOf = function(a, args)
  for i = 0, a.n - 1 do if strict_eq(a[i], args[1]) then return i + 0.0 end end
  return -1.0
end
ARRPROTO.includes = function(a, args) return ARRPROTO.indexOf(a, args) >= 0 end
local function rel_index(i, n, d)
  if i == nil then return d end
  i = floor(tonum(i)); if i < 0 then i = math.max(n + i, 0) end
  return math.min(i, n)
end
ARRPROTO.slice = function(a, args)
  local s, e = rel_index(args[1], a.n, 0), rel_index(args[2], a.n, a.n)
  local r = new_arr()
  for i = s, e - 1 do r[r.n] = a[i]; r.n = r.n + 1 end
  return r
end
ARRPROTO.concat = function(a, args)
  local r = ARRPROTO.slice(a, { n = 0 })
  for i = 1, args.n or #args do
    local x = args[i]
    if type(x) == "table" and x.__k == "arr" then for j = 0, x.n - 1 do r[r.n] = x[j]; r.n = r.n + 1 end
    else r[r.n] = x; r.n = r.n + 1 end
  end
  return r
end
ARRPROTO.fill = function(a, args)
  local s, e = rel_index(args[2], a.n, 0), rel_index(args[3], a.n, a.n)
  for i = s, e - 1 do a[i] = args[1] end
  return a
end
ARRPROTO.reverse = function(a)
  local t = arr_items(a)
  for i = 1, #t do a[i - 1] = t[a.n - i + 1] end
  return a
end
ARRPROTO.sort = function(a, args)
  local t = arr_items(a)
  local f = args[1]
  table.sort(t, function(x, y)
    if f then return tonum(call(f, nil, { x, y, n = 2 })) < 0 end
    return tostr(x) < tostr(y)
  end)
  for i = 1, #t do a[i - 1] = t[i] end
  return a
end
ARRPROTO.flat = function(a)
  local r = new_arr()
  for i = 0, a.n - 1 do
    local x = a[i]
    if type(x) == "table" and x.__k == "arr" then for j = 0, x.n - 1 do r[r.n] = x[j]; r.n = r.n + 1 end
    else r[r.n] = x; r.n = r.n + 1 end
  end
  return r
end
ARRPROTO.keys = function(a) local r = new_arr(); for i = 0, a.n - 1 do r[i] = i + 0.0 end; r.n = a.n; return r end
ARRPROTO.entries = function(a)
  local r = new_arr()
  for i = 0, a.n - 1 do r[i] = new_arr({ i + 0.0, a[i] }, 2) end
  r.n = a.n; return r
end

STRPROTO.toUpperCase = function(s) return s:upper() end
STRPROTO.toLowerCase = function(s) return s:lower() end
STRPROTO.trim = function(s) return (s:gsub("^%s+", ""):gsub("%s+$", "")) end
STRPROTO.charAt = function(s, a) local i = floor(argn(a, 1, 0)); return s:sub(i + 1, i + 1) end
STRPROTO.slice = function(s, a)
  local st, e = rel_index(a[1], #s, 0), rel_index(a[2], #s, #s)
  return s:sub(st + 1, e)
end
STRPROTO.substring = function(s, a)
  local st, e = math.max(0, floor(argn(a, 1, 0))), a[2] and math.max(0, floor(tonum(a[2]))) or #s
  if st > e then st, e = e, st end
  return s:sub(st + 1, e)
end
STRPROTO.indexOf = function(s, a) local i = s:find(tostr(a[1]), 1, true); return i and (i - 1.0) or -1.0 end
STRPROTO.includes = function(s, a) return s:find(tostr(a[1]), 1, true) ~= nil end
STRPROTO.startsWith = function(s, a) local p = tostr(a[1]); return s:sub(1, #p) == p end
STRPROTO.endsWith = function(s, a) local p = tostr(a[1]); return p == "" or s:sub(-#p) == p end
STRPROTO.padStart = function(s, a)
  local n, ch = floor(argn(a, 1, 0)), a[2] and tostr(a[2]) or " "
  if ch == "" then return s end
  local pad = ""
  while #s + #pad < n do pad = pad .. ch end
  return pad:sub(1, math.max(n - #s, 0)) .. s
end
STRPROTO.padEnd = function(s, a)
  local n, ch = floor(argn(a, 1, 0)), a[2] and tostr(a[2]) or " "
  while #s < n do s = s .. ch end
  return s
end
STRPROTO["repeat"] = function(s, a) return s:rep(floor(argn(a, 1, 0))) end
STRPROTO.concat = function(s, a) for i = 1, a.n or #a do s = s .. tostr(a[i]) end return s end
STRPROTO.split = function(s, a)
  local sep = a[1] and tostr(a[1]) or nil
  local r = new_arr()
  if sep == nil then r[0] = s; r.n = 1; return r end
  if sep == "" then for i = 1, #s do r[i - 1] = s:sub(i, i) end; r.n = #s; return r end
  local st = 1
  while true do
    local i, j = s:find(sep, st, true)
    if not i then break end
    r[r.n] = s:sub(st, i - 1); r.n = r.n + 1; st = j + 1
  end
  r[r.n] = s:sub(st); r.n = r.n + 1
  return r
end
STRPROTO.replace = function(s, a)
  local pat, rep = tostr(a[1]), a[2]
  local i, j = s:find(pat, 1, true)
  if not i then return s end
  local r = type(rep) == "string" and rep or tostr(call(rep, nil, { pat, n = 1 }))
  return s:sub(1, i - 1) .. r .. s:sub(j + 1)
end
STRPROTO.replaceAll = function(s, a)
  local pat, rep = tostr(a[1]), tostr(a[2])
  local out, st = {}, 1
  while true do
    local i, j = s:find(pat, st, true)
    if not i or pat == "" then break end
    out[#out + 1] = s:sub(st, i - 1); out[#out + 1] = rep; st = j + 1
  end
  out[#out + 1] = s:sub(st)
  return concat(out)
end
STRPROTO.toString = function(s) return s end
NUMPROTO.toFixed = function(x, a)
  local d = floor(argn(a, 1, 0))
  return fmt("%." .. d .. "f", x)
end
NUMPROTO.toString = function(x) return tostr(x) end
FNPROTO.call = function(f, a)
  local rest = { n = math.max((a.n or #a) - 1, 0) }
  for i = 2, a.n or #a do rest[i - 1] = a[i] end
  return call(f, a[1], rest)
end
FNPROTO.apply = function(f, a)
  local list = a[2] and arr_items(a[2]) or {}
  list.n = a[2] and a[2].n or 0
  return call(f, a[1], list)
end
FNPROTO.bind = function(f, a)
  local bound = a[1]
  return function(_, b) return call(f, bound, b) end
end

local function make_builtins()
  local G = {}
  G.Math = JSMath
  G.Number = { __k = "ns", p = {
    EPSILON = 2.220446049250313e-16, MAX_VALUE = 1.7976931348623157e308, MIN_VALUE = 5e-324,
    POSITIVE_INFINITY = math.huge, NEGATIVE_INFINITY = -math.huge, NaN = 0 / 0,
    MAX_SAFE_INTEGER = 9007199254740991.0,
    isFinite = function(_, a) local x = a[1]; return type(x) == "number" and x == x and x ~= math.huge and x ~= -math.huge end,
    isInteger = function(_, a) local x = a[1]; return type(x) == "number" and x == floor(x) end,
    isNaN = function(_, a) local x = a[1]; return type(x) == "number" and x ~= x end,
    parseFloat = function(_, a) local m = tostr(a[1]):match("^%s*([-+]?%d*%.?%d*[eE]?[-+]?%d*)"); return tonumber(m or "") or 0 / 0 end,
  } }
  G.Number.p.parseInt = function(_, a) local m = tostr(a[1]):match("^%s*([-+]?%d+)"); return m and tonumber(m) + 0.0 or 0 / 0 end
  G.parseFloat, G.parseInt = G.Number.p.parseFloat, G.Number.p.parseInt
  G.isNaN = function(_, a) local x = tonum(a[1]); return x ~= x end
  G.isFinite = function(_, a) local x = tonum(a[1]); return x == x and x ~= math.huge and x ~= -math.huge end
  G.NaN, G.Infinity = 0 / 0, math.huge
  G.String = function(_, a) return tostr(a[1]) end
  G.Boolean = function(_, a) return truthy(a[1]) end
  local Array = { __k = "cls", name = "Array", statics = {} }
  Array.new = function(a)
    if (a.n or #a) == 1 and type(a[1]) == "number" then local r = new_arr(); r.n = floor(a[1]); return r end
    return new_arr(a, a.n)
  end
  Array.statics.isArray = function(_, a) return type(a[1]) == "table" and a[1].__k == "arr" end
  Array.statics.from = function(_, a)
    local src, f = a[1], a[2]
    local r = new_arr()
    local n, get
    if type(src) == "table" and src.__k == "arr" then n = src.n; get = function(i) return src[i] end
    elseif type(src) == "string" then n = #src; get = function(i) return src:sub(i + 1, i + 1) end
    else n = floor(tonum(getprop(src, "length") or 0)); get = function() return nil end end
    for i = 0, n - 1 do
      local v = get(i)
      if f then v = call(f, nil, { v, i + 0.0, n = 2 }) end
      r[i] = v
    end
    r.n = n
    return r
  end
  Array.statics.of = function(_, a) return new_arr(a, a.n) end
  M._Array = Array
  G.Array = Array
  local Object = { __k = "cls", name = "Object", statics = {} }
  Object.new = function() return new_obj() end
  local function okeys(o)
    local r = new_arr()
    if type(o) == "table" and o.__k == "obj" then
      for _, k in ipairs(o.keys) do if o.p[k] ~= nil then r[r.n] = k; r.n = r.n + 1 end end
    elseif type(o) == "table" and o.__k == "arr" then
      for i = 0, o.n - 1 do r[i] = tostr(i + 0.0) end; r.n = o.n
    end
    return r
  end
  Object.statics.keys = function(_, a) return okeys(a[1]) end
  Object.statics.values = function(_, a)
    local ks, r = okeys(a[1]), new_arr()
    for i = 0, ks.n - 1 do r[i] = getprop(a[1], ks[i]) end
    r.n = ks.n; return r
  end
  Object.statics.entries = function(_, a)
    local ks, r = okeys(a[1]), new_arr()
    for i = 0, ks.n - 1 do r[i] = new_arr({ ks[i], getprop(a[1], ks[i]) }, 2) end
    r.n = ks.n; return r
  end
  Object.statics.assign = function(_, a)
    local t = a[1]
    for i = 2, a.n or #a do
      local s = a[i]
      if type(s) == "table" and s.__k == "obj" then for _, k in ipairs(s.keys) do setprop(t, k, s.p[k]) end end
    end
    return t
  end
  Object.statics.freeze = function(_, a) return a[1] end
  G.Object = Object
  G.JSON = { __k = "ns", p = {
    stringify = function(_, a) return "{}" end,
  } }
  local console = { __k = "ns", p = {} }
  local function clog(_, a)
    local t = {}
    for i = 1, a.n or #a do t[i] = tostr(a[i]) end
    M.console[#M.console + 1] = concat(t, " ")
  end
  console.p.log, console.p.warn, console.p.error, console.p.info = clog, clog, clog, clog
  G.console = console
  return G
end
M.console = {}

-- ======================================================================
-- 2. three.js runtime
-- ======================================================================
local THREE = {}          -- class name -> class object {__k="cls", def=class table}
local classes = {}        -- def tables: {name=, super=, m={methods}, get=, set=}
M.THREE = THREE

local function defclass(name, super, ctor)
  local def = { name = name, super = super and classes[super], m = {} }
  if def.super then
    local sup = def.super
    def.get, def.set = sup.get, sup.set
    def.F_obj, def.F_mesh, def.F_inst, def.F_group = sup.F_obj, sup.F_mesh, sup.F_inst, sup.F_group
  end
  classes[name] = def
  local cls = { __k = "cls", name = name, def = def }
  cls.new = function(args) return ctor(args or { n = 0 }) end
  THREE[name] = cls
  return def, cls
end
local function nat(def) return { cls = def } end
local function A(args, i, d) local v = args[i]; if v == nil then return d end; return v end

-- Vector2 -------------------------------------------------------------------
local V2 = defclass("Vector2", nil, function(a)
  local v = nat(classes.Vector2); v.x = A(a, 1, 0.0); v.y = A(a, 2, 0.0); return v
end)
local function vec2(x, y) local v = nat(V2); v.x = x; v.y = y; return v end
V2.m.isVector2 = true
V2.m.set = function(v, a) v.x = a[1]; v.y = a[2]; return v end
V2.m.clone = function(v) return vec2(v.x, v.y) end
V2.m.copy = function(v, a) v.x = a[1].x; v.y = a[1].y; return v end
V2.m.add = function(v, a) v.x = v.x + a[1].x; v.y = v.y + a[1].y; return v end
V2.m.sub = function(v, a) v.x = v.x - a[1].x; v.y = v.y - a[1].y; return v end
V2.m.multiplyScalar = function(v, a) v.x = v.x * a[1]; v.y = v.y * a[1]; return v end
V2.m.length = function(v) return sqrt(v.x * v.x + v.y * v.y) end

-- Vector3 -------------------------------------------------------------------
local V3 = defclass("Vector3", nil, function(a)
  local v = nat(classes.Vector3); v.x = A(a, 1, 0.0); v.y = A(a, 2, 0.0); v.z = A(a, 3, 0.0); return v
end)
local function vec3(x, y, z) local v = nat(V3); v.x = x; v.y = y; v.z = z; return v end
M.vec3 = vec3
V3.tostr = function(v) return fmt("Vector3(%s, %s, %s)", tostr(v.x), tostr(v.y), tostr(v.z)) end
local vm = V3.m
vm.isVector3 = true
vm.set = function(v, a) v.x = a[1]; v.y = a[2]; v.z = a[3]; return v end
vm.setScalar = function(v, a) v.x = a[1]; v.y = a[1]; v.z = a[1]; return v end
vm.setX = function(v, a) v.x = a[1]; return v end
vm.setY = function(v, a) v.y = a[1]; return v end
vm.setZ = function(v, a) v.z = a[1]; return v end
vm.clone = function(v) return vec3(v.x, v.y, v.z) end
vm.copy = function(v, a) local s = a[1]; v.x = s.x; v.y = s.y; v.z = s.z; return v end
vm.add = function(v, a) local s = a[1]; v.x = v.x + s.x; v.y = v.y + s.y; v.z = v.z + s.z; return v end
vm.addScalar = function(v, a) local s = a[1]; v.x = v.x + s; v.y = v.y + s; v.z = v.z + s; return v end
vm.addVectors = function(v, a) local p, q = a[1], a[2]; v.x = p.x + q.x; v.y = p.y + q.y; v.z = p.z + q.z; return v end
vm.addScaledVector = function(v, a) local s, k = a[1], a[2]; v.x = v.x + s.x * k; v.y = v.y + s.y * k; v.z = v.z + s.z * k; return v end
vm.sub = function(v, a) local s = a[1]; v.x = v.x - s.x; v.y = v.y - s.y; v.z = v.z - s.z; return v end
vm.subScalar = function(v, a) local s = a[1]; v.x = v.x - s; v.y = v.y - s; v.z = v.z - s; return v end
vm.subVectors = function(v, a) local p, q = a[1], a[2]; v.x = p.x - q.x; v.y = p.y - q.y; v.z = p.z - q.z; return v end
vm.multiply = function(v, a) local s = a[1]; v.x = v.x * s.x; v.y = v.y * s.y; v.z = v.z * s.z; return v end
vm.multiplyScalar = function(v, a) local s = a[1]; v.x = v.x * s; v.y = v.y * s; v.z = v.z * s; return v end
vm.multiplyVectors = function(v, a) local p, q = a[1], a[2]; v.x = p.x * q.x; v.y = p.y * q.y; v.z = p.z * q.z; return v end
vm.divide = function(v, a) local s = a[1]; v.x = v.x / s.x; v.y = v.y / s.y; v.z = v.z / s.z; return v end
vm.divideScalar = function(v, a) return vm.multiplyScalar(v, { 1 / a[1] }) end
vm.negate = function(v) v.x = -v.x; v.y = -v.y; v.z = -v.z; return v end
vm.dot = function(v, a) local s = a[1]; return v.x * s.x + v.y * s.y + v.z * s.z end
vm.lengthSq = function(v) return v.x * v.x + v.y * v.y + v.z * v.z end
vm.length = function(v) return sqrt(v.x * v.x + v.y * v.y + v.z * v.z) end
vm.manhattanLength = function(v) return abs(v.x) + abs(v.y) + abs(v.z) end
vm.normalize = function(v)
  local l = vm.length(v); if l == 0 then l = 1 end
  return vm.divideScalar(v, { l })
end
vm.setLength = function(v, a)
  vm.normalize(v); return vm.multiplyScalar(v, { a[1] })
end
vm.cross = function(v, a) return vm.crossVectors(v, { v, a[1] }) end
vm.crossVectors = function(v, a)
  local p, q = a[1], a[2]
  local ax, ay, az = p.x, p.y, p.z
  local bx, by, bz = q.x, q.y, q.z
  v.x = ay * bz - az * by; v.y = az * bx - ax * bz; v.z = ax * by - ay * bx
  return v
end
vm.distanceToSquared = function(v, a) local s = a[1]; local dx, dy, dz = v.x - s.x, v.y - s.y, v.z - s.z; return dx * dx + dy * dy + dz * dz end
vm.distanceTo = function(v, a) return sqrt(vm.distanceToSquared(v, a)) end
vm.lerp = function(v, a) local s, t = a[1], a[2]; v.x = v.x + (s.x - v.x) * t; v.y = v.y + (s.y - v.y) * t; v.z = v.z + (s.z - v.z) * t; return v end
vm.lerpVectors = function(v, a)
  local p, q, t = a[1], a[2], a[3]
  v.x = p.x + (q.x - p.x) * t; v.y = p.y + (q.y - p.y) * t; v.z = p.z + (q.z - p.z) * t
  return v
end
vm.equals = function(v, a) local s = a[1]; return v.x == s.x and v.y == s.y and v.z == s.z end
vm.toArray = function(v) return new_arr({ v.x, v.y, v.z }, 3) end
vm.min = function(v, a) local s = a[1]; v.x = math.min(v.x, s.x); v.y = math.min(v.y, s.y); v.z = math.min(v.z, s.z); return v end
vm.max = function(v, a) local s = a[1]; v.x = math.max(v.x, s.x); v.y = math.max(v.y, s.y); v.z = math.max(v.z, s.z); return v end
vm.applyMatrix4 = function(v, a)
  local e = a[1].e
  local x, y, z = v.x, v.y, v.z
  local w = 1 / (e[4] * x + e[8] * y + e[12] * z + e[16])
  v.x = (e[1] * x + e[5] * y + e[9] * z + e[13]) * w
  v.y = (e[2] * x + e[6] * y + e[10] * z + e[14]) * w
  v.z = (e[3] * x + e[7] * y + e[11] * z + e[15]) * w
  return v
end
vm.applyQuaternion = function(v, a)
  local q = a[1]
  local vx, vy, vz = v.x, v.y, v.z
  local qx, qy, qz, qw = q._x, q._y, q._z, q._w
  local tx = 2 * (qy * vz - qz * vy)
  local ty = 2 * (qz * vx - qx * vz)
  local tz = 2 * (qx * vy - qy * vx)
  v.x = vx + qw * tx + qy * tz - qz * ty
  v.y = vy + qw * ty + qz * tx - qx * tz
  v.z = vz + qw * tz + qx * ty - qy * tx
  return v
end
vm.setFromMatrixPosition = function(v, a) local e = a[1].e; v.x = e[13]; v.y = e[14]; v.z = e[15]; return v end
vm.setFromMatrixColumn = function(v, a)
  local e, i = a[1].e, floor(a[2]) * 4
  v.x = e[i + 1]; v.y = e[i + 2]; v.z = e[i + 3]; return v
end

-- Quaternion ------------------------------------------------------------------
local QU = defclass("Quaternion", nil, function(a)
  local q = nat(classes.Quaternion); q._x = A(a, 1, 0.0); q._y = A(a, 2, 0.0); q._z = A(a, 3, 0.0); q._w = A(a, 4, 1.0)
  return q
end)
local function quat(x, y, z, w) local q = nat(QU); q._x = x; q._y = y; q._z = z; q._w = w; return q end
local qchanged   -- keeps an Object3D's rotation in step with its quaternion
QU.get = function(q, k)
  if k == "x" then return true, q._x elseif k == "y" then return true, q._y
  elseif k == "z" then return true, q._z elseif k == "w" then return true, q._w end
  return false
end
QU.set = function(q, k, v)
  if k == "x" then q._x = v elseif k == "y" then q._y = v elseif k == "z" then q._z = v elseif k == "w" then q._w = v
  else return false end
  qchanged(q); return true
end
local qm = QU.m
qm.isQuaternion = true
qm.set = function(q, a) q._x = a[1]; q._y = a[2]; q._z = a[3]; q._w = a[4]; qchanged(q); return q end
qm.clone = function(q) return quat(q._x, q._y, q._z, q._w) end
qm.copy = function(q, a) local s = a[1]; q._x = s._x; q._y = s._y; q._z = s._z; q._w = s._w; qchanged(q); return q end
qm.identity = function(q) return qm.set(q, { 0.0, 0.0, 0.0, 1.0 }) end
qm.setFromEuler = function(q, a)
  local eu, update = a[1], a[2]
  local x, y, z, order = eu._x, eu._y, eu._z, eu._order
  local c1, c2, c3 = cos(x / 2), cos(y / 2), cos(z / 2)
  local s1, s2, s3 = sin(x / 2), sin(y / 2), sin(z / 2)
  if order == "XYZ" then
    q._x = s1 * c2 * c3 + c1 * s2 * s3; q._y = c1 * s2 * c3 - s1 * c2 * s3
    q._z = c1 * c2 * s3 + s1 * s2 * c3; q._w = c1 * c2 * c3 - s1 * s2 * s3
  elseif order == "YXZ" then
    q._x = s1 * c2 * c3 + c1 * s2 * s3; q._y = c1 * s2 * c3 - s1 * c2 * s3
    q._z = c1 * c2 * s3 - s1 * s2 * c3; q._w = c1 * c2 * c3 + s1 * s2 * s3
  elseif order == "ZXY" then
    q._x = s1 * c2 * c3 - c1 * s2 * s3; q._y = c1 * s2 * c3 + s1 * c2 * s3
    q._z = c1 * c2 * s3 + s1 * s2 * c3; q._w = c1 * c2 * c3 - s1 * s2 * s3
  elseif order == "ZYX" then
    q._x = s1 * c2 * c3 - c1 * s2 * s3; q._y = c1 * s2 * c3 + s1 * c2 * s3
    q._z = c1 * c2 * s3 - s1 * s2 * c3; q._w = c1 * c2 * c3 + s1 * s2 * s3
  elseif order == "YZX" then
    q._x = s1 * c2 * c3 + c1 * s2 * s3; q._y = c1 * s2 * c3 + s1 * c2 * s3
    q._z = c1 * c2 * s3 - s1 * s2 * c3; q._w = c1 * c2 * c3 - s1 * s2 * s3
  elseif order == "XZY" then
    q._x = s1 * c2 * c3 - c1 * s2 * s3; q._y = c1 * s2 * c3 - s1 * c2 * s3
    q._z = c1 * c2 * s3 + s1 * s2 * c3; q._w = c1 * c2 * c3 + s1 * s2 * s3
  end
  if update ~= false then qchanged(q) end
  return q
end
qm.setFromAxisAngle = function(q, a)
  local axis, angle = a[1], a[2]
  local half = angle / 2
  local s = sin(half)
  q._x = axis.x * s; q._y = axis.y * s; q._z = axis.z * s; q._w = cos(half)
  qchanged(q); return q
end
qm.length = function(q) return sqrt(q._x * q._x + q._y * q._y + q._z * q._z + q._w * q._w) end
qm.lengthSq = function(q) return q._x * q._x + q._y * q._y + q._z * q._z + q._w * q._w end
qm.normalize = function(q)
  local l = qm.length(q)
  if l == 0 then q._x = 0.0; q._y = 0.0; q._z = 0.0; q._w = 1.0
  else
    l = 1 / l
    q._x = q._x * l; q._y = q._y * l; q._z = q._z * l; q._w = q._w * l
  end
  qchanged(q); return q
end
qm.setFromUnitVectors = function(q, a)
  local vf, vt = a[1], a[2]
  local r = vf.x * vt.x + vf.y * vt.y + vf.z * vt.z + 1
  if r < 2.220446049250313e-16 then
    r = 0
    if abs(vf.x) > abs(vf.z) then
      q._x = -vf.y; q._y = vf.x; q._z = 0.0; q._w = r
    else
      q._x = 0.0; q._y = -vf.z; q._z = vf.y; q._w = r
    end
  else
    q._x = vf.y * vt.z - vf.z * vt.y
    q._y = vf.z * vt.x - vf.x * vt.z
    q._z = vf.x * vt.y - vf.y * vt.x
    q._w = r
  end
  return qm.normalize(q)
end
qm.setFromRotationMatrix = function(q, a)
  local te = a[1].e
  local m11, m12, m13 = te[1], te[5], te[9]
  local m21, m22, m23 = te[2], te[6], te[10]
  local m31, m32, m33 = te[3], te[7], te[11]
  local trace = m11 + m22 + m33
  if trace > 0 then
    local s = 0.5 / sqrt(trace + 1.0)
    q._w = 0.25 / s; q._x = (m32 - m23) * s; q._y = (m13 - m31) * s; q._z = (m21 - m12) * s
  elseif m11 > m22 and m11 > m33 then
    local s = 2.0 * sqrt(1.0 + m11 - m22 - m33)
    q._w = (m32 - m23) / s; q._x = 0.25 * s; q._y = (m12 + m21) / s; q._z = (m13 + m31) / s
  elseif m22 > m33 then
    local s = 2.0 * sqrt(1.0 + m22 - m11 - m33)
    q._w = (m13 - m31) / s; q._x = (m12 + m21) / s; q._y = 0.25 * s; q._z = (m23 + m32) / s
  else
    local s = 2.0 * sqrt(1.0 + m33 - m11 - m22)
    q._w = (m21 - m12) / s; q._x = (m13 + m31) / s; q._y = (m23 + m32) / s; q._z = 0.25 * s
  end
  qchanged(q); return q
end
qm.multiplyQuaternions = function(q, a)
  local p, r = a[1], a[2]
  local qax, qay, qaz, qaw = p._x, p._y, p._z, p._w
  local qbx, qby, qbz, qbw = r._x, r._y, r._z, r._w
  q._x = qax * qbw + qaw * qbx + qay * qbz - qaz * qby
  q._y = qay * qbw + qaw * qby + qaz * qbx - qax * qbz
  q._z = qaz * qbw + qaw * qbz + qax * qby - qay * qbx
  q._w = qaw * qbw - qax * qbx - qay * qby - qaz * qbz
  qchanged(q); return q
end
qm.multiply = function(q, a) return qm.multiplyQuaternions(q, { q, a[1] }) end
qm.premultiply = function(q, a) return qm.multiplyQuaternions(q, { a[1], q }) end
qm.conjugate = function(q) q._x = -q._x; q._y = -q._y; q._z = -q._z; qchanged(q); return q end
qm.invert = qm.conjugate
qm.dot = function(q, a) local s = a[1]; return q._x * s._x + q._y * s._y + q._z * s._z + q._w * s._w end

-- Matrix4 (elements e[1..16] = three.js te[0..15], column-major) ---------------
local MA = defclass("Matrix4", nil, function(a)
  local m = nat(classes.Matrix4)
  m.e = { 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0 }
  if (a.n or #a) >= 16 then classes.Matrix4.m.set(m, a) end
  return m
end)
local function mat4() return THREE.Matrix4.new({ n = 0 }) end
M.mat4 = mat4
MA.get = function(m, k)
  if k == "elements" then
    local arr = new_arr(); for i = 1, 16 do arr[i - 1] = m.e[i] end; arr.n = 16; return true, arr
  end
  return false
end
local mm = MA.m
mm.isMatrix4 = true
mm.set = function(m, a)
  local te = m.e
  te[1] = a[1]; te[5] = a[2]; te[9] = a[3]; te[13] = a[4]
  te[2] = a[5]; te[6] = a[6]; te[10] = a[7]; te[14] = a[8]
  te[3] = a[9]; te[7] = a[10]; te[11] = a[11]; te[15] = a[12]
  te[4] = a[13]; te[8] = a[14]; te[12] = a[15]; te[16] = a[16]
  return m
end
mm.identity = function(m) return mm.set(m, { 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0 }) end
mm.copy = function(m, a) local s = a[1].e; local te = m.e; for i = 1, 16 do te[i] = s[i] end; return m end
mm.clone = function(m) local r = mat4(); return mm.copy(r, { m }) end
mm.fromArray = function(m, a)
  local arr, off = a[1], floor(A(a, 2, 0))
  for i = 1, 16 do m.e[i] = arr[off + i - 1] end
  return m
end
mm.toArray = function(m) local arr = new_arr(); for i = 1, 16 do arr[i - 1] = m.e[i] end; arr.n = 16; return arr end
local function mul16(te, ae, be)
  local a11, a12, a13, a14 = ae[1], ae[5], ae[9], ae[13]
  local a21, a22, a23, a24 = ae[2], ae[6], ae[10], ae[14]
  local a31, a32, a33, a34 = ae[3], ae[7], ae[11], ae[15]
  local a41, a42, a43, a44 = ae[4], ae[8], ae[12], ae[16]
  local b11, b12, b13, b14 = be[1], be[5], be[9], be[13]
  local b21, b22, b23, b24 = be[2], be[6], be[10], be[14]
  local b31, b32, b33, b34 = be[3], be[7], be[11], be[15]
  local b41, b42, b43, b44 = be[4], be[8], be[12], be[16]
  te[1] = a11 * b11 + a12 * b21 + a13 * b31 + a14 * b41
  te[5] = a11 * b12 + a12 * b22 + a13 * b32 + a14 * b42
  te[9] = a11 * b13 + a12 * b23 + a13 * b33 + a14 * b43
  te[13] = a11 * b14 + a12 * b24 + a13 * b34 + a14 * b44
  te[2] = a21 * b11 + a22 * b21 + a23 * b31 + a24 * b41
  te[6] = a21 * b12 + a22 * b22 + a23 * b32 + a24 * b42
  te[10] = a21 * b13 + a22 * b23 + a23 * b33 + a24 * b43
  te[14] = a21 * b14 + a22 * b24 + a23 * b34 + a24 * b44
  te[3] = a31 * b11 + a32 * b21 + a33 * b31 + a34 * b41
  te[7] = a31 * b12 + a32 * b22 + a33 * b32 + a34 * b42
  te[11] = a31 * b13 + a32 * b23 + a33 * b33 + a34 * b43
  te[15] = a31 * b14 + a32 * b24 + a33 * b34 + a34 * b44
  te[4] = a41 * b11 + a42 * b21 + a43 * b31 + a44 * b41
  te[8] = a41 * b12 + a42 * b22 + a43 * b32 + a44 * b42
  te[12] = a41 * b13 + a42 * b23 + a43 * b33 + a44 * b43
  te[16] = a41 * b14 + a42 * b24 + a43 * b34 + a44 * b44
end
M.mul16 = mul16
mm.multiplyMatrices = function(m, a) mul16(m.e, a[1].e, a[2].e); return m end
mm.multiply = function(m, a) return mm.multiplyMatrices(m, { m, a[1] }) end
mm.premultiply = function(m, a) return mm.multiplyMatrices(m, { a[1], m }) end
mm.makeTranslation = function(m, a)
  local x, y, z = a[1], a[2], a[3]
  if type(x) == "table" then x, y, z = x.x, x.y, x.z end
  return mm.set(m, { 1.0, 0.0, 0.0, x, 0.0, 1.0, 0.0, y, 0.0, 0.0, 1.0, z, 0.0, 0.0, 0.0, 1.0 })
end
mm.makeRotationX = function(m, a)
  local c, s = cos(a[1]), sin(a[1])
  return mm.set(m, { 1.0, 0.0, 0.0, 0.0, 0.0, c, -s, 0.0, 0.0, s, c, 0.0, 0.0, 0.0, 0.0, 1.0 })
end
mm.makeRotationY = function(m, a)
  local c, s = cos(a[1]), sin(a[1])
  return mm.set(m, { c, 0.0, s, 0.0, 0.0, 1.0, 0.0, 0.0, -s, 0.0, c, 0.0, 0.0, 0.0, 0.0, 1.0 })
end
mm.makeRotationZ = function(m, a)
  local c, s = cos(a[1]), sin(a[1])
  return mm.set(m, { c, -s, 0.0, 0.0, s, c, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0 })
end
mm.makeRotationAxis = function(m, a)
  local axis, angle = a[1], a[2]
  local c, s = cos(angle), sin(angle)
  local t = 1 - c
  local x, y, z = axis.x, axis.y, axis.z
  local tx, ty = t * x, t * y
  return mm.set(m, {
    tx * x + c, tx * y - s * z, tx * z + s * y, 0.0,
    tx * y + s * z, ty * y + c, ty * z - s * x, 0.0,
    tx * z - s * y, ty * z + s * x, t * z * z + c, 0.0,
    0.0, 0.0, 0.0, 1.0 })
end
mm.makeScale = function(m, a)
  return mm.set(m, { a[1], 0.0, 0.0, 0.0, 0.0, a[2], 0.0, 0.0, 0.0, 0.0, a[3], 0.0, 0.0, 0.0, 0.0, 1.0 })
end
mm.scale = function(m, a)
  local te, v = m.e, a[1]
  local x, y, z = v.x, v.y, v.z
  te[1] = te[1] * x; te[5] = te[5] * y; te[9] = te[9] * z
  te[2] = te[2] * x; te[6] = te[6] * y; te[10] = te[10] * z
  te[3] = te[3] * x; te[7] = te[7] * y; te[11] = te[11] * z
  te[4] = te[4] * x; te[8] = te[8] * y; te[12] = te[12] * z
  return m
end
mm.setPosition = function(m, a)
  local x, y, z = a[1], a[2], a[3]
  if type(x) == "table" then x, y, z = x.x, x.y, x.z end
  m.e[13] = x; m.e[14] = y; m.e[15] = z; return m
end
mm.compose = function(m, a)
  local p, q, s = a[1], a[2], a[3]
  local te = m.e
  local x, y, z, w = q._x, q._y, q._z, q._w
  local x2, y2, z2 = x + x, y + y, z + z
  local xx, xy, xz = x * x2, x * y2, x * z2
  local yy, yz, zz = y * y2, y * z2, z * z2
  local wx, wy, wz = w * x2, w * y2, w * z2
  local sx, sy, sz = s.x, s.y, s.z
  te[1] = (1 - (yy + zz)) * sx; te[2] = (xy + wz) * sx; te[3] = (xz - wy) * sx; te[4] = 0.0
  te[5] = (xy - wz) * sy; te[6] = (1 - (xx + zz)) * sy; te[7] = (yz + wx) * sy; te[8] = 0.0
  te[9] = (xz + wy) * sz; te[10] = (yz - wx) * sz; te[11] = (1 - (xx + yy)) * sz; te[12] = 0.0
  te[13] = p.x; te[14] = p.y; te[15] = p.z; te[16] = 1.0
  return m
end
mm.makeRotationFromQuaternion = function(m, a)
  return mm.compose(m, { vec3(0.0, 0.0, 0.0), a[1], vec3(1.0, 1.0, 1.0) })
end
mm.makeRotationFromEuler = function(m, a)
  local q = quat(0.0, 0.0, 0.0, 1.0)
  qm.setFromEuler(q, { a[1], false })
  return mm.makeRotationFromQuaternion(m, { q })
end
mm.determinant = function(m)
  local te = m.e
  local n11, n12, n13, n14 = te[1], te[5], te[9], te[13]
  local n21, n22, n23, n24 = te[2], te[6], te[10], te[14]
  local n31, n32, n33, n34 = te[3], te[7], te[11], te[15]
  local n41, n42, n43, n44 = te[4], te[8], te[12], te[16]
  return n41 * (n14 * n23 * n32 - n13 * n24 * n32 - n14 * n22 * n33 + n12 * n24 * n33 + n13 * n22 * n34 - n12 * n23 * n34)
    + n42 * (n11 * n23 * n34 - n11 * n24 * n33 + n14 * n21 * n33 - n13 * n21 * n34 + n13 * n24 * n31 - n14 * n23 * n31)
    + n43 * (n11 * n24 * n32 - n11 * n22 * n34 - n14 * n21 * n32 + n12 * n21 * n34 + n14 * n22 * n31 - n12 * n24 * n31)
    + n44 * (-n13 * n22 * n31 - n11 * n23 * n32 + n11 * n22 * n33 + n13 * n21 * n32 - n12 * n21 * n33 + n12 * n23 * n31)
end
mm.invert = function(m)
  local te = m.e
  local n11, n21, n31, n41 = te[1], te[2], te[3], te[4]
  local n12, n22, n32, n42 = te[5], te[6], te[7], te[8]
  local n13, n23, n33, n43 = te[9], te[10], te[11], te[12]
  local n14, n24, n34, n44 = te[13], te[14], te[15], te[16]
  local t11 = n23 * n34 * n42 - n24 * n33 * n42 + n24 * n32 * n43 - n22 * n34 * n43 - n23 * n32 * n44 + n22 * n33 * n44
  local t12 = n14 * n33 * n42 - n13 * n34 * n42 - n14 * n32 * n43 + n12 * n34 * n43 + n13 * n32 * n44 - n12 * n33 * n44
  local t13 = n13 * n24 * n42 - n14 * n23 * n42 + n14 * n22 * n43 - n12 * n24 * n43 - n13 * n22 * n44 + n12 * n23 * n44
  local t14 = n14 * n23 * n32 - n13 * n24 * n32 - n14 * n22 * n33 + n12 * n24 * n33 + n13 * n22 * n34 - n12 * n23 * n34
  local det = n11 * t11 + n21 * t12 + n31 * t13 + n41 * t14
  if det == 0 then for i = 1, 16 do te[i] = 0.0 end; return m end
  local d = 1 / det
  te[1] = t11 * d
  te[2] = (n24 * n33 * n41 - n23 * n34 * n41 - n24 * n31 * n43 + n21 * n34 * n43 + n23 * n31 * n44 - n21 * n33 * n44) * d
  te[3] = (n22 * n34 * n41 - n24 * n32 * n41 + n24 * n31 * n42 - n21 * n34 * n42 - n22 * n31 * n44 + n21 * n32 * n44) * d
  te[4] = (n23 * n32 * n41 - n22 * n33 * n41 - n23 * n31 * n42 + n21 * n33 * n42 + n22 * n31 * n43 - n21 * n32 * n43) * d
  te[5] = t12 * d
  te[6] = (n13 * n34 * n41 - n14 * n33 * n41 + n14 * n31 * n43 - n11 * n34 * n43 - n13 * n31 * n44 + n11 * n33 * n44) * d
  te[7] = (n14 * n32 * n41 - n12 * n34 * n41 - n14 * n31 * n42 + n11 * n34 * n42 + n12 * n31 * n44 - n11 * n32 * n44) * d
  te[8] = (n12 * n33 * n41 - n13 * n32 * n41 + n13 * n31 * n42 - n11 * n33 * n42 - n12 * n31 * n43 + n11 * n32 * n43) * d
  te[9] = t13 * d
  te[10] = (n14 * n23 * n41 - n13 * n24 * n41 - n14 * n21 * n43 + n11 * n24 * n43 + n13 * n21 * n44 - n11 * n23 * n44) * d
  te[11] = (n12 * n24 * n41 - n14 * n22 * n41 + n14 * n21 * n42 - n11 * n24 * n42 - n12 * n21 * n44 + n11 * n22 * n44) * d
  te[12] = (n13 * n22 * n41 - n12 * n23 * n41 - n13 * n21 * n42 + n11 * n23 * n42 + n12 * n21 * n43 - n11 * n22 * n43) * d
  te[13] = t14 * d
  te[14] = (n13 * n24 * n31 - n14 * n23 * n31 + n14 * n21 * n33 - n11 * n24 * n33 - n13 * n21 * n34 + n11 * n23 * n34) * d
  te[15] = (n14 * n22 * n31 - n12 * n24 * n31 - n14 * n21 * n32 + n11 * n24 * n32 + n12 * n21 * n34 - n11 * n22 * n34) * d
  te[16] = (n12 * n23 * n31 - n13 * n22 * n31 + n13 * n21 * n32 - n11 * n23 * n32 + n12 * n21 * n33 - n11 * n22 * n33) * d
  return m
end
mm.extractRotation = function(m, a)
  local me, te = a[1].e, m.e
  local sx = 1 / sqrt(me[1] * me[1] + me[2] * me[2] + me[3] * me[3])
  local sy = 1 / sqrt(me[5] * me[5] + me[6] * me[6] + me[7] * me[7])
  local sz = 1 / sqrt(me[9] * me[9] + me[10] * me[10] + me[11] * me[11])
  te[1] = me[1] * sx; te[2] = me[2] * sx; te[3] = me[3] * sx; te[4] = 0.0
  te[5] = me[5] * sy; te[6] = me[6] * sy; te[7] = me[7] * sy; te[8] = 0.0
  te[9] = me[9] * sz; te[10] = me[10] * sz; te[11] = me[11] * sz; te[12] = 0.0
  te[13] = 0.0; te[14] = 0.0; te[15] = 0.0; te[16] = 1.0
  return m
end
mm.lookAt = function(m, a)
  local eye, target, up = a[1], a[2], a[3]
  local te = m.e
  local z = vm.subVectors(vec3(0, 0, 0), { eye, target })
  if vm.lengthSq(z) == 0 then z.z = 1 end
  vm.normalize(z)
  local x = vm.crossVectors(vec3(0, 0, 0), { up, z })
  if vm.lengthSq(x) == 0 then
    if abs(up.z) == 1 then z.x = z.x + 0.0001 else z.z = z.z + 0.0001 end
    vm.normalize(z)
    vm.crossVectors(x, { up, z })
  end
  vm.normalize(x)
  local y = vm.crossVectors(vec3(0, 0, 0), { z, x })
  te[1] = x.x; te[5] = y.x; te[9] = z.x
  te[2] = x.y; te[6] = y.y; te[10] = z.y
  te[3] = x.z; te[7] = y.z; te[11] = z.z
  return m
end
mm.decompose = function(m, a)
  local position, q, scale = a[1], a[2], a[3]
  local te = m.e
  local sx = sqrt(te[1] * te[1] + te[2] * te[2] + te[3] * te[3])
  local sy = sqrt(te[5] * te[5] + te[6] * te[6] + te[7] * te[7])
  local sz = sqrt(te[9] * te[9] + te[10] * te[10] + te[11] * te[11])
  if mm.determinant(m) < 0 then sx = -sx end
  position.x = te[13]; position.y = te[14]; position.z = te[15]
  local r = mm.clone(m)
  local ix, iy, iz = 1 / sx, 1 / sy, 1 / sz
  r.e[1] = r.e[1] * ix; r.e[2] = r.e[2] * ix; r.e[3] = r.e[3] * ix
  r.e[5] = r.e[5] * iy; r.e[6] = r.e[6] * iy; r.e[7] = r.e[7] * iy
  r.e[9] = r.e[9] * iz; r.e[10] = r.e[10] * iz; r.e[11] = r.e[11] * iz
  qm.setFromRotationMatrix(q, { r })
  scale.x = sx; scale.y = sy; scale.z = sz
  return m
end
vm.applyEuler = function(v, a)
  local q = quat(0.0, 0.0, 0.0, 1.0)
  qm.setFromEuler(q, { a[1], false })
  return vm.applyQuaternion(v, { q })
end
vm.applyAxisAngle = function(v, a)
  local q = quat(0.0, 0.0, 0.0, 1.0)
  qm.setFromAxisAngle(q, { a[1], a[2] })
  return vm.applyQuaternion(v, { q })
end

-- Euler -----------------------------------------------------------------------
local EU = defclass("Euler", nil, function(a)
  local e = nat(classes.Euler); e._x = A(a, 1, 0.0); e._y = A(a, 2, 0.0); e._z = A(a, 3, 0.0); e._order = A(a, 4, "XYZ")
  return e
end)
local function echanged(e) if e._q then qm.setFromEuler(e._q, { e, false }) end end
function qchanged(q) if q._rot then EU.m.setFromQuaternion(q._rot, { q, nil, false }) end end
EU.get = function(e, k)
  if k == "x" then return true, e._x elseif k == "y" then return true, e._y
  elseif k == "z" then return true, e._z elseif k == "order" then return true, e._order end
  return false
end
EU.set = function(e, k, v)
  if k == "x" then e._x = v elseif k == "y" then e._y = v elseif k == "z" then e._z = v elseif k == "order" then e._order = v
  else return false end
  echanged(e); return true
end
local em = EU.m
em.isEuler = true
em.set = function(e, a)
  e._x = a[1]; e._y = a[2]; e._z = a[3]; e._order = a[4] or e._order
  echanged(e); return e
end
em.copy = function(e, a) local s = a[1]; e._x = s._x; e._y = s._y; e._z = s._z; e._order = s._order; echanged(e); return e end
em.clone = function(e) return THREE.Euler.new({ e._x, e._y, e._z, e._order, n = 4 }) end
em.setFromRotationMatrix = function(e, a)
  local te, order, update = a[1].e, a[2] or e._order, a[3]
  local m11, m12, m13 = te[1], te[5], te[9]
  local m21, m22, m23 = te[2], te[6], te[10]
  local m31, m32, m33 = te[3], te[7], te[11]
  local function clamp(x) if x < -1 then return -1 elseif x > 1 then return 1 end return x end
  local atan2, asin = math.atan, math.asin
  if order == "XYZ" then
    e._y = asin(clamp(m13))
    if abs(m13) < 0.9999999 then e._x = atan2(-m23, m33); e._z = atan2(-m12, m11)
    else e._x = atan2(m32, m22); e._z = 0.0 end
  elseif order == "YXZ" then
    e._x = asin(-clamp(m23))
    if abs(m23) < 0.9999999 then e._y = atan2(m13, m33); e._z = atan2(m21, m22)
    else e._y = atan2(-m31, m11); e._z = 0.0 end
  elseif order == "ZXY" then
    e._x = asin(clamp(m32))
    if abs(m32) < 0.9999999 then e._y = atan2(-m31, m33); e._z = atan2(-m12, m22)
    else e._y = 0.0; e._z = atan2(m21, m11) end
  elseif order == "ZYX" then
    e._y = asin(-clamp(m31))
    if abs(m31) < 0.9999999 then e._x = atan2(m32, m33); e._z = atan2(m21, m11)
    else e._x = 0.0; e._z = atan2(-m12, m22) end
  elseif order == "YZX" then
    e._z = asin(clamp(m21))
    if abs(m21) < 0.9999999 then e._x = atan2(-m23, m22); e._y = atan2(-m31, m11)
    else e._x = 0.0; e._y = atan2(m13, m33) end
  elseif order == "XZY" then
    e._z = asin(-clamp(m12))
    if abs(m12) < 0.9999999 then e._x = atan2(m32, m22); e._y = atan2(m13, m11)
    else e._x = atan2(-m23, m33); e._y = 0.0 end
  end
  e._order = order
  if update ~= false then echanged(e) end
  return e
end
em.setFromQuaternion = function(e, a)
  local m = mm.makeRotationFromQuaternion(mat4(), { a[1] })
  return em.setFromRotationMatrix(e, { m, a[2], a[3] })
end

-- Object3D family ------------------------------------------------------------
-- An object stores only what the scene touched: position, rotation/quaternion,
-- scale, matrix, matrixWorld, children and material are created on first
-- access (P(o, k) internally, the class get hook from JavaScript), so a leaf
-- mesh costs a few hundred bytes. Class flags (F_obj, F_mesh, ...) live on
-- the class; JavaScript sees them as isObject3D / isMesh / ... .
local O3 = defclass("Object3D", nil, nil)
O3.F_obj = true
local obj_id = 0
local function init_object3d(o)
  o.name = ""
  o.parent = NULL
  return o
end
-- rotation (Euler) and quaternion are created separately; once both exist
-- they are linked and kept in step, as three.js does with onChange callbacks
local function new_rotation(o)
  local rot = THREE.Euler.new({ n = 0 })
  local q = rawget(o, "quaternion")
  if q then EU.m.setFromQuaternion(rot, { q, nil, false }); rot._q = q; q._rot = rot end
  return rot
end
local function new_quaternion(o)
  local q = quat(0.0, 0.0, 0.0, 1.0)
  local rot = rawget(o, "rotation")
  if rot then qm.setFromEuler(q, { rot, false }); rot._q = q; q._rot = rot end
  return q
end
local IDENT16 = { 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0 }
-- World matrices are not stored per object: M.world(o) composes them from
-- the parent chain (parent.matrixWorld * matrix, as updateMatrixWorld does),
-- and an object keeps one (o._mw) only once the scene reads .matrixWorld;
-- world updates then keep that copy current.
local world_e
local function mw(o)
  local e = rawget(o, "_mw")
  if not e then e = world_e(o); o._mw = e end
  return e
end
local O3_LAZY = {
  position = function() return vec3(0.0, 0.0, 0.0) end,
  scale = function() return vec3(1.0, 1.0, 1.0) end,
  rotation = new_rotation,
  quaternion = new_quaternion,
  matrix = function() return mat4() end,
  matrixWorld = function(o) local m = nat(MA); m.e = mw(o); return m end,
  id = function() obj_id = obj_id + 1; return obj_id + 0.0 end,
  children = function() return new_arr() end,
  material = function() return new_obj() end,
  up = function() return vec3(0.0, 1.0, 0.0) end,
  userData = function() return new_obj() end,
  uuid = function(o) return "obj-" .. floor(o.id) end,
  type = function(o) return o.cls.name end,
  visible = function() return true end,
  castShadow = function() return false end,
  receiveShadow = function() return false end,
  frustumCulled = function() return true end,
  matrixAutoUpdate = function() return true end,
  matrixWorldAutoUpdate = function() return true end,
  matrixWorldNeedsUpdate = function() return false end,
  renderOrder = function() return 0.0 end,
  layers = function() return new_obj() end,
  animations = function() return new_arr() end,
}
O3.get = function(o, k)
  local f = O3_LAZY[k]
  if f then local v = f(o); rawset(o, k, v); return true, v end
  return false
end
local function P(o, k)
  local v = rawget(o, k)
  if v == nil then local _, lv = O3.get(o, k); return lv end
  return v
end
local EMPTY = new_arr()
local function kids(o) return rawget(o, "children") or EMPTY end
local function isobj(c) return type(c) == "table" and rawget(c, "cls") ~= nil and c.cls.F_obj == true end
M.isobj = isobj

THREE.Object3D.new = function() return init_object3d(nat(O3)) end
local om = O3.m
om.isObject3D = true
om.add = function(o, a)
  for i = 1, a.n or #a do
    local c = a[i]
    if c ~= o and isobj(c) then
      if c.parent ~= NULL then om.remove(c.parent, { c, n = 1 }) end
      c.parent = o
      local ch = P(o, "children")
      ch[ch.n] = c; ch.n = ch.n + 1
    end
  end
  return o
end
om.remove = function(o, a)
  for i = 1, a.n or #a do
    local c = a[i]
    local ch = kids(o)
    for j = 0, ch.n - 1 do
      if ch[j] == c then
        for k = j + 1, ch.n - 1 do ch[k - 1] = ch[k] end
        ch[ch.n - 1] = nil; ch.n = ch.n - 1
        c.parent = NULL
        break
      end
    end
  end
  return o
end
om.removeFromParent = function(o) if o.parent ~= NULL then om.remove(o.parent, { o, n = 1 }) end return o end
om.attach = function(o, a) return om.add(o, a) end
om.clear = function(o) local ch = kids(o); while ch.n > 0 do om.remove(o, { ch[0], n = 1 }) end return o end

local V_ZERO, V_ONE, Q_ID = vec3(0.0, 0.0, 0.0), vec3(1.0, 1.0, 1.0), quat(0.0, 0.0, 0.0, 1.0)
local Q_TMP = quat(0.0, 0.0, 0.0, 1.0)
local function compose_trs(o, m)
  local q = rawget(o, "quaternion")
  if not q then
    local rot = rawget(o, "rotation")
    if rot then q = qm.setFromEuler(Q_TMP, { rot, false }) else q = Q_ID end
  end
  return mm.compose(m, { rawget(o, "position") or V_ZERO, q, rawget(o, "scale") or V_ONE })
end
om.updateMatrix = function(o) compose_trs(o, P(o, "matrix")) end
-- local matrix elements: composed from position/quaternion/scale (a fresh
-- table), or the object's own .matrix when matrixAutoUpdate is false; an
-- object that holds a .matrix gets it refreshed, as updateMatrix does
local function local_e(o)
  if o.matrixAutoUpdate == false then return P(o, "matrix").e end
  local m = rawget(o, "matrix")
  if m then compose_trs(o, m); return m.e end
  local t = { e = {} }
  compose_trs(o, t)
  return t.e
end
-- world elements of o: parent world * local, top-down like updateMatrixWorld
function world_e(o)
  local l = local_e(o)
  if o.parent == NULL then return l end
  local we = {}
  mul16(we, world_e(o.parent), l)
  return we
end
M.world = world_e
-- refresh the stored world matrices below o (only objects that hold one)
local function world_update(o, pe)
  local l = local_e(o)
  local we
  if pe == nil then we = l else we = {}; mul16(we, pe, l) end
  local own = rawget(o, "_mw")
  if own then for i = 1, 16 do own[i] = we[i] end end
  local ch = kids(o)
  for i = 0, ch.n - 1 do world_update(ch[i], we) end
end
om.updateMatrixWorld = function(o)
  world_update(o, o.parent ~= NULL and world_e(o.parent) or nil)
end
om.updateWorldMatrix = function(o, a)
  local down = a[2]
  local own = rawget(o, "_mw")
  local we = world_e(o)
  if own then for i = 1, 16 do own[i] = we[i] end end
  if truthy(down) then
    local ch = kids(o)
    for i = 0, ch.n - 1 do world_update(ch[i], we) end
  end
end
om.applyMatrix4 = function(o, a)
  local m = P(o, "matrix")
  if o.matrixAutoUpdate ~= false then compose_trs(o, m) end
  mm.premultiply(m, { a[1] })
  mm.decompose(m, { P(o, "position"), P(o, "quaternion"), P(o, "scale") })
end
om.applyQuaternion = function(o, a) qm.premultiply(P(o, "quaternion"), { a[1] }); return o end
om.setRotationFromAxisAngle = function(o, a) qm.setFromAxisAngle(P(o, "quaternion"), a) end
om.setRotationFromEuler = function(o, a) qm.setFromEuler(P(o, "quaternion"), { a[1], true }) end
om.setRotationFromQuaternion = function(o, a) qm.copy(P(o, "quaternion"), a) end
om.rotateOnAxis = function(o, a)
  local q = quat(0.0, 0.0, 0.0, 1.0)
  qm.setFromAxisAngle(q, { a[1], a[2] })
  qm.multiply(P(o, "quaternion"), { q })
  return o
end
om.rotateOnWorldAxis = function(o, a)
  local q = quat(0.0, 0.0, 0.0, 1.0)
  qm.setFromAxisAngle(q, { a[1], a[2] })
  qm.premultiply(P(o, "quaternion"), { q })
  return o
end
om.rotateX = function(o, a) return om.rotateOnAxis(o, { vec3(1.0, 0.0, 0.0), a[1] }) end
om.rotateY = function(o, a) return om.rotateOnAxis(o, { vec3(0.0, 1.0, 0.0), a[1] }) end
om.rotateZ = function(o, a) return om.rotateOnAxis(o, { vec3(0.0, 0.0, 1.0), a[1] }) end
om.translateOnAxis = function(o, a)
  local v = vm.copy(vec3(0, 0, 0), { a[1] })
  vm.applyQuaternion(v, { rawget(o, "quaternion") or Q_ID })
  vm.add(P(o, "position"), { vm.multiplyScalar(v, { a[2] }) })
  return o
end
om.translateX = function(o, a) return om.translateOnAxis(o, { vec3(1.0, 0.0, 0.0), a[1] }) end
om.translateY = function(o, a) return om.translateOnAxis(o, { vec3(0.0, 1.0, 0.0), a[1] }) end
om.translateZ = function(o, a) return om.translateOnAxis(o, { vec3(0.0, 0.0, 1.0), a[1] }) end
om.lookAt = function(o, a)
  local target
  if type(a[1]) == "table" and getprop(a[1], "isVector3") then target = vm.clone(a[1]) else target = vec3(a[1], a[2], a[3]) end
  om.updateWorldMatrix(o, { true, false })
  local position = vm.setFromMatrixPosition(vec3(0, 0, 0), { P(o, "matrixWorld") })
  local m1 = mat4()
  local up = P(o, "up")
  if o.cls.F_cam or o.cls.F_light then mm.lookAt(m1, { position, target, up })
  else mm.lookAt(m1, { target, position, up }) end
  local q = P(o, "quaternion")
  qm.setFromRotationMatrix(q, { m1 })
  if o.parent ~= NULL then
    mm.extractRotation(m1, { P(o.parent, "matrixWorld") })
    local q1 = quat(0.0, 0.0, 0.0, 1.0)
    qm.setFromRotationMatrix(q1, { m1 })
    qm.premultiply(q, { qm.invert(q1) })
  end
end
om.getWorldPosition = function(o, a)
  om.updateWorldMatrix(o, { true, false })
  return vm.setFromMatrixPosition(a[1] or vec3(0, 0, 0), { P(o, "matrixWorld") })
end
om.localToWorld = function(o, a) om.updateWorldMatrix(o, { true, false }); return vm.applyMatrix4(a[1], { P(o, "matrixWorld") }) end
om.traverse = function(o, a)
  call(a[1], nil, { o, n = 1 })
  local ch = kids(o)
  for i = 0, ch.n - 1 do om.traverse(ch[i], a) end
end
om.traverseVisible = om.traverse
om.getObjectByName = function(o, a)
  if o.name == a[1] then return o end
  local ch = kids(o)
  for i = 0, ch.n - 1 do
    local r = om.getObjectByName(ch[i], a)
    if r then return r end
  end
  return nil
end
local function copy_object(dst, src, recursive)
  dst.name = src.name
  for _, k in ipairs({ "position", "scale" }) do
    if rawget(src, k) then vm.copy(P(dst, k), { src[k] }) end
  end
  local srot, sq = rawget(src, "rotation"), rawget(src, "quaternion")
  if srot then em.copy(P(dst, "rotation"), { srot }) end
  if sq then qm.copy(P(dst, "quaternion"), { sq }) end
  if rawget(src, "up") then vm.copy(P(dst, "up"), { src.up }) end
  if rawget(src, "matrix") then mm.copy(P(dst, "matrix"), { src.matrix }) end
  if rawget(src, "_mw") then dst._mw = { unpack(src._mw) } end
  dst.matrixAutoUpdate = rawget(src, "matrixAutoUpdate")
  dst.visible = rawget(src, "visible")
  if recursive then
    local ch = kids(src)
    for i = 0, ch.n - 1 do om.add(dst, { om.clone(ch[i], { true }), n = 1 }) end
  end
  return dst
end
om.clone = function(o, a)
  local recursive = not (a and a[1] == false)
  local c
  if o.cls.F_inst then
    c = THREE.InstancedMesh.new({ o.geometry, rawget(o, "material"), o.count, n = 3 })
    for i = 1, #o.instances do c.instances[i] = { unpack(o.instances[i]) } end
  elseif o.cls.F_mesh then c = THREE.Mesh.new({ o.geometry, rawget(o, "material"), n = 2 })
  else c = THREE[o.cls.name] and THREE[o.cls.name].new({ n = 0 }) or THREE.Object3D.new() end
  return copy_object(c, o, recursive)
end
om.copy = function(o, a) return copy_object(o, a[1], not (a[2] == false)) end

local GR = defclass("Group", "Object3D", nil)
GR.F_group = true; GR.m.isGroup = true
THREE.Group.new = function() return init_object3d(nat(GR)) end
local SC = defclass("Scene", "Object3D", nil)
SC.m.isScene = true
THREE.Scene.new = function() return init_object3d(nat(SC)) end
local ME = defclass("Mesh", "Object3D", nil)
ME.F_mesh = true; ME.m.isMesh = true
THREE.Mesh.new = function(a)
  local m = init_object3d(nat(ME))
  m.geometry = a[1] or THREE.BufferGeometry.new({ n = 0 })
  if a[2] ~= nil then m.material = a[2] end
  return m
end
local IM = defclass("InstancedMesh", "Mesh", nil)
IM.F_mesh = true; IM.F_inst = true; IM.m.isInstancedMesh = true
THREE.InstancedMesh.new = function(a)
  local m = init_object3d(nat(IM))
  m.geometry = a[1]
  if a[2] ~= nil then m.material = a[2] end
  m.count = A(a, 3, 1.0)
  m.instances = {}
  local ident = { 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0 }
  for i = 1, floor(m.count) do m.instances[i] = { unpack(ident) } end
  local ia = new_obj(); obj_set(ia, "needsUpdate", false); obj_set(ia, "count", m.count)
  m.instanceMatrix = ia
  return m
end
IM.m.setMatrixAt = function(m, a)
  local i = floor(a[1]) + 1
  local e = {}
  for k = 1, 16 do e[k] = f32(a[2].e[k]) end   -- instanceMatrix is a Float32Array
  m.instances[i] = e
end
IM.m.getMatrixAt = function(m, a)
  local e = m.instances[floor(a[1]) + 1]
  for k = 1, 16 do a[2].e[k] = e[k] end
  return a[2]
end
IM.m.setColorAt = function() end
-- lines/points/lights/cameras: kept in the graph, never exported as meshes
local function other_new(def)
  return function(a)
    local o = init_object3d(nat(def))
    if a[1] ~= nil then o.geometry = a[1] end
    if a[2] ~= nil then o.material = a[2] end
    return o
  end
end
for _, nm in ipairs({ "Line", "LineSegments", "LineLoop", "Points", "Sprite", "Bone", "LOD",
  "PerspectiveCamera", "OrthographicCamera", "AmbientLight", "DirectionalLight", "PointLight", "SpotLight",
  "HemisphereLight", "RectAreaLight" }) do
  local def = defclass(nm, "Object3D", nil)
  if nm:find("Light") then def.F_light = true; def.m.isLight = true end
  if nm:find("Camera") then def.F_cam = true; def.m.isCamera = true end
  THREE[nm].new = other_new(def)
end

-- materials, colours, textures: accepted, ignored ------------------------------
local PASSIVE_M = {
  clone = function(o) local c = {}; for k, v in pairs(o) do c[k] = v end; return c end,
  set = function(o) return o end, dispose = function() end,
}
PASSIVE_M.setHex, PASSIVE_M.setRGB, PASSIVE_M.setHSL, PASSIVE_M.copy = PASSIVE_M.set, PASSIVE_M.set, PASSIVE_M.set, PASSIVE_M.set
local function passive(nm)
  local def = defclass(nm, nil, nil)
  def.m = PASSIVE_M
  THREE[nm].new = function(a)
    local o = nat(def)
    local opts = a[1]
    if type(opts) == "table" and opts.__k == "obj" then for _, k in ipairs(opts.keys) do rawset(o, k, opts.p[k]) end end
    return o
  end
end
for _, nm in ipairs({ "MeshBasicMaterial", "MeshStandardMaterial", "MeshPhongMaterial", "MeshLambertMaterial",
  "MeshPhysicalMaterial", "MeshNormalMaterial", "MeshToonMaterial", "MeshMatcapMaterial", "MeshDepthMaterial",
  "LineBasicMaterial", "LineDashedMaterial", "PointsMaterial", "SpriteMaterial", "ShaderMaterial", "Material",
  "Color", "Texture", "CanvasTexture", "DataTexture" }) do passive(nm) end
for k, v in pairs({ DoubleSide = 2.0, FrontSide = 0.0, BackSide = 1.0, MathUtils = nil }) do THREE[k] = v end
THREE.MathUtils = { __k = "ns", p = {
  degToRad = function(_, a) return a[1] * (math.pi / 180) end,
  radToDeg = function(_, a) return a[1] * (180 / math.pi) end,
  clamp = function(_, a) return math.max(a[2], math.min(a[3], a[1])) end,
  lerp = function(_, a) return (1 - a[3]) * a[1] + a[3] * a[2] end,
  DEG2RAD = math.pi / 180, RAD2DEG = 180 / math.pi,
} }

-- ======================================================================
-- 2b. geometry: descriptors built lazily into float32 position buffers
-- ======================================================================
-- A geometry holds its generator (kind + parameters) and the list of
-- matrices applied to it (rotateX/translate/applyMatrix4/...), in order.
-- build() runs the generator and each matrix, rounding every coordinate to
-- float32 after each step, as a three.js Float32BufferAttribute does.
local GEOM = {}      -- kind -> generator(params) -> pos(flat), index(0-based) or nil
local BG = defclass("BufferGeometry", nil, nil)
-- g = {kind, p (generator parameters), args (constructor arguments, when
-- they differ from p), ops (matrices, when any)}; the rest is lazy
local function new_geom(kind, params, def)
  local g = nat(def or BG)
  g.kind = kind; g.p = params
  return g
end
BG.m.isBufferGeometry = true
BG.get = function(g, k)
  local v
  if k == "parameters" then
    v = new_obj()
    local args = rawget(g, "args") or g.p
    for i, nm in ipairs(g.cls.pnames or {}) do obj_set(v, nm, args[i]) end
  elseif k == "attributes" then v = new_obj()
  elseif k == "index" then return true, NULL
  elseif k == "type" then return true, g.cls.name
  elseif k == "uuid" then return true, "geom-" .. tostring(g):sub(-8)
  elseif k == "groups" then v = new_arr()
  else return false end
  rawset(g, k, v)
  return true, v
end
THREE.BufferGeometry.new = function() return new_geom("buffer", {}) end
local bm = BG.m
local function push_op(g, m)
  local ops = rawget(g, "ops")
  if not ops then ops = {}; g.ops = ops end
  ops[#ops + 1] = { unpack(m.e) }
  return g
end
bm.applyMatrix4 = function(g, a) return push_op(g, a[1]) end
bm.rotateX = function(g, a) return push_op(g, mm.makeRotationX(mat4(), { a[1] })) end
bm.rotateY = function(g, a) return push_op(g, mm.makeRotationY(mat4(), { a[1] })) end
bm.rotateZ = function(g, a) return push_op(g, mm.makeRotationZ(mat4(), { a[1] })) end
bm.translate = function(g, a) return push_op(g, mm.makeTranslation(mat4(), { a[1], a[2], a[3] })) end
bm.scale = function(g, a) return push_op(g, mm.makeScale(mat4(), { a[1], a[2], a[3] })) end
bm.applyQuaternion = function(g, a) return push_op(g, mm.makeRotationFromQuaternion(mat4(), { a[1] })) end
bm.clone = function(g)
  local c = new_geom(g.kind, g.p, g.cls)
  c.args = rawget(g, "args")
  if rawget(g, "ops") then c.ops = {}; for i, op in ipairs(g.ops) do c.ops[i] = op end end
  c.nonindexed = g.nonindexed
  c.user_pos, c.user_index = g.user_pos, g.user_index
  return c
end
bm.toNonIndexed = function(g) local c = bm.clone(g); c.nonindexed = true; return c end
bm.computeVertexNormals = function() end
-- Box3 (min/max corners) for computeBoundingBox / center / getCenter / getSize
local B3 = defclass("Box3", nil, nil)
THREE.Box3.new = function(a)
  local b = nat(B3)
  b.min = a[1] or vec3(math.huge, math.huge, math.huge)
  b.max = a[2] or vec3(-math.huge, -math.huge, -math.huge)
  return b
end
B3.m.getCenter = function(b, a)
  local t = a[1] or vec3(0, 0, 0)
  return vm.multiplyScalar(vm.addVectors(t, { b.min, b.max }), { 0.5 })
end
B3.m.getSize = function(b, a) return vm.subVectors(a[1] or vec3(0, 0, 0), { b.max, b.min }) end
bm.computeBoundingBox = function(g)
  local pos = M.build(g)
  local lo, hi = vec3(math.huge, math.huge, math.huge), vec3(-math.huge, -math.huge, -math.huge)
  for i = 1, #pos, 3 do
    local x, y, z = pos[i], pos[i + 1], pos[i + 2]
    if x < lo.x then lo.x = x end; if y < lo.y then lo.y = y end; if z < lo.z then lo.z = z end
    if x > hi.x then hi.x = x end; if y > hi.y then hi.y = y end; if z > hi.z then hi.z = z end
  end
  g.boundingBox = THREE.Box3.new({ lo, hi, n = 2 })
end
bm.center = function(g, a)
  bm.computeBoundingBox(g)
  local c = B3.m.getCenter(g.boundingBox, {})
  vm.negate(c)
  bm.translate(g, { c.x, c.y, c.z })
  if a and a[1] then vm.copy(a[1], { c }) end
  return g
end
bm.computeBoundingSphere = function() end
bm.normalizeNormals = function() end
bm.dispose = function() end
bm.deleteAttribute = function(g) return g end
bm.addGroup = function() end
bm.setAttribute = function(g, a)
  if a[1] == "position" then
    local attr = a[2]
    local pos = {}
    local src = attr.array
    for i = 0, src.n - 1 do pos[i + 1] = f32(src[i]) end
    g.user_pos = pos
  end
  setprop(g.attributes, a[1], a[2])
  return g
end
bm.getAttribute = function(g, a) return getprop(g.attributes, a[1]) end
bm.setIndex = function(g, a)
  local src = a[1]
  if type(src) == "table" and rawget(src, "cls") then src = src.array end
  if type(src) == "table" and src.__k == "arr" then
    local idx = {}
    for i = 0, src.n - 1 do idx[i + 1] = floor(src[i]) end
    g.user_index = idx
  end
  g.index = src
  return g
end
bm.setFromPoints = function(g, a)
  local pts, pos = a[1], {}
  for i = 0, pts.n - 1 do
    local p = pts[i]
    pos[#pos + 1] = f32(p.x); pos[#pos + 1] = f32(p.y); pos[#pos + 1] = f32(p.z or 0.0)
  end
  g.user_pos = pos
  return g
end

-- BufferAttribute (for hand-built geometry)
local BA = defclass("BufferAttribute", nil, nil)
local function mk_attr(a)
  local o = nat(BA)
  local arr = a[1]
  if type(arr) == "table" and rawget(arr, "cls") and arr.array then arr = arr.array end
  o.array = arr; o.itemSize = A(a, 2, 3.0); o.count = (arr.n or 0) / o.itemSize
  o.needsUpdate = false
  return o
end
THREE.BufferAttribute.new = mk_attr
for _, nm in ipairs({ "Float32BufferAttribute", "Uint16BufferAttribute", "Uint32BufferAttribute" }) do
  defclass(nm, "BufferAttribute", nil)
  THREE[nm].new = mk_attr
end
for _, nm in ipairs({ "Float32Array", "Uint16Array", "Uint32Array", "Int32Array", "Float64Array" }) do
  local def = defclass(nm, nil, nil)
  THREE[nm].new = function(a)
    local o = nat(def)
    local src = a[1]
    if type(src) == "number" then local r = new_arr(); for i = 0, src - 1 do r[i] = 0.0 end; r.n = floor(src); o.array = r
    else o.array = src end
    return o
  end
end

-- generators (three.js r170/r175 vertex and index order). Each generator
-- is called twice: gen(g, nil, V) streams the vertices V(x, y, z) as doubles
-- (build rounds and transforms them), gen(g, emit) streams the triangles as
-- 0-based vertex indices emit(a, b, c); no array is built on either pass.
GEOM.buffer = function(g, emit, V)
  if not emit then
    local up = g.user_pos or {}
    for i = 1, #up - 2, 3 do V(up[i], up[i + 1], up[i + 2]) end
    return
  end
  local idx = g.user_index
  if idx then for i = 1, #idx - 2, 3 do emit(idx[i], idx[i + 1], idx[i + 2]) end
  else for i = 0, #(g.user_pos or {}) // 3 - 3, 3 do emit(i, i + 1, i + 2) end end
end

GEOM.box = function(g, emit, V)
  local width, height, depth, wS, hS, dS = unpack(g.p, 1, 6)
  wS, hS, dS = floor(wS), floor(hS), floor(dS)
  local nverts = 0
  local function plane(u, v, w, udir, vdir, pw, ph, pd, gridX, gridY)
    local gx1, gy1 = gridX + 1, gridY + 1
    if not emit then
      local segW, segH = pw / gridX, ph / gridY
      local wh, hh, dh = pw / 2, ph / 2, pd / 2
      local vec = { x = 0.0, y = 0.0, z = 0.0 }
      for iy = 0, gy1 - 1 do
        local y = iy * segH - hh
        for ix = 0, gx1 - 1 do
          local x = ix * segW - wh
          vec[u] = x * udir; vec[v] = y * vdir; vec[w] = dh
          V(vec.x, vec.y, vec.z)
        end
      end
    else
      for iy = 0, gridY - 1 do
        for ix = 0, gridX - 1 do
          local a = nverts + ix + gx1 * iy
          local b = nverts + ix + gx1 * (iy + 1)
          local c = nverts + (ix + 1) + gx1 * (iy + 1)
          local d = nverts + (ix + 1) + gx1 * iy
          emit(a, b, d); emit(b, c, d)
        end
      end
    end
    nverts = nverts + gx1 * gy1
  end
  plane("z", "y", "x", -1, -1, depth, height, width, dS, hS)
  plane("z", "y", "x", 1, -1, depth, height, -width, dS, hS)
  plane("x", "z", "y", 1, 1, width, depth, height, wS, dS)
  plane("x", "z", "y", 1, -1, width, depth, -height, wS, dS)
  plane("x", "y", "z", 1, -1, width, height, depth, wS, hS)
  plane("x", "y", "z", -1, -1, width, height, -depth, wS, hS)
  return
end

GEOM.cylinder = function(g, emit, V)
  local rT, rB, height, radial, hS, openEnded, thetaStart, thetaLength = unpack(g.p, 1, 8)
  radial, hS = floor(radial), floor(hS)
  local halfHeight = height / 2
  local r1 = radial + 1
  if not emit then
    for y = 0, hS do
      local v = y / hS
      local radius = v * (rB - rT) + rT
      for x = 0, radial do
        local u = x / radial
        local theta = u * thetaLength + thetaStart
        local st, ct = sin(theta), cos(theta)
        V(radius * st, -v * height + halfHeight, radius * ct)
      end
    end
  else
    -- torso: row y, column x -> y * (radial + 1) + x
    for x = 0, radial - 1 do
      for y = 0, hS - 1 do
        local a, b = y * r1 + x, (y + 1) * r1 + x
        local c, d = (y + 1) * r1 + x + 1, y * r1 + x + 1
        if rT > 0 or y ~= 0 then emit(a, b, d) end
        if rB > 0 or y ~= hS - 1 then emit(b, c, d) end
      end
    end
  end
  local index = (hS + 1) * r1
  local function cap(top)
    local cstart = index
    local radius = top and rT or rB
    local sign = top and 1 or -1
    local cend = cstart + radial
    if not emit then
      for _ = 1, radial do
        V(0.0, halfHeight * sign, 0.0)
      end
      for x = 0, radial do
        local u = x / radial
        local theta = u * thetaLength + thetaStart
        local ct, st = cos(theta), sin(theta)
        V(radius * st, halfHeight * sign, radius * ct)
      end
    else
      for x = 0, radial - 1 do
        local c, i = cstart + x, cend + x
        if top then emit(i, i + 1, c) else emit(i + 1, i, c) end
      end
    end
    index = cend + r1
  end
  if not truthy(openEnded) then
    if rT > 0 then cap(true) end
    if rB > 0 then cap(false) end
  end
  return
end

GEOM.sphere = function(g, emit, V)
  local radius, wS, hS, phiStart, phiLength, thetaStart, thetaLength = unpack(g.p, 1, 7)
  wS = math.max(3, floor(wS)); hS = math.max(2, floor(hS))
  local thetaEnd = math.min(thetaStart + thetaLength, math.pi)
  local w1 = wS + 1
  if not emit then
    for iy = 0, hS do
      local v = iy / hS
      for ix = 0, wS do
        local u = ix / wS
        V(-radius * cos(phiStart + u * phiLength) * sin(thetaStart + v * thetaLength),
          radius * cos(thetaStart + v * thetaLength),
          radius * sin(phiStart + u * phiLength) * sin(thetaStart + v * thetaLength))
      end
    end
    return
  end
  for iy = 0, hS - 1 do
    for ix = 0, wS - 1 do
      local a, b = iy * w1 + ix + 1, iy * w1 + ix
      local c, d = (iy + 1) * w1 + ix, (iy + 1) * w1 + ix + 1
      if iy ~= 0 or thetaStart > 0 then emit(a, b, d) end
      if iy ~= hS - 1 or thetaEnd < math.pi then emit(b, c, d) end
    end
  end
end

GEOM.torus = function(g, emit, V)
  local radius, tube, radial, tubular, arc = unpack(g.p, 1, 5)
  radial, tubular = floor(radial), floor(tubular)
  if not emit then
    for j = 0, radial do
      for i = 0, tubular do
        local u = i / tubular * arc
        local v = j / radial * math.pi * 2
        V((radius + tube * cos(v)) * cos(u),
          (radius + tube * cos(v)) * sin(u),
          tube * sin(v))
      end
    end
    return
  end
  for j = 1, radial do
    for i = 1, tubular do
      local a = (tubular + 1) * j + i - 1
      local b = (tubular + 1) * (j - 1) + i - 1
      local c = (tubular + 1) * (j - 1) + i
      local d = (tubular + 1) * j + i
      emit(a, b, d); emit(b, c, d)
    end
  end
end

GEOM.plane = function(g, emit, V)
  local width, height, wS, hS = unpack(g.p, 1, 4)
  local wh, hh = width / 2, height / 2
  local gx, gy = floor(wS), floor(hS)
  local gx1, gy1 = gx + 1, gy + 1
  if not emit then
    local sw, sh = width / gx, height / gy
    for iy = 0, gy1 - 1 do
      local y = iy * sh - hh
      for ix = 0, gx1 - 1 do
        local x = ix * sw - wh
        V(x, -y, 0.0)
      end
    end
    return
  end
  for iy = 0, gy - 1 do
    for ix = 0, gx - 1 do
      local a = ix + gx1 * iy
      local b = ix + gx1 * (iy + 1)
      local c = (ix + 1) + gx1 * (iy + 1)
      local d = (ix + 1) + gx1 * iy
      emit(a, b, d); emit(b, c, d)
    end
  end
end

GEOM.circle = function(g, emit, V)
  local radius, segments, thetaStart, thetaLength = unpack(g.p, 1, 4)
  segments = math.max(3, segments)
  if not emit then
    V(0.0, 0.0, 0.0)
    for s = 0, floor(segments) do
      local seg = thetaStart + s / segments * thetaLength
      V(radius * cos(seg), radius * sin(seg), 0.0)
    end
    return
  end
  for i = 1, floor(segments) do emit(i, i + 1, 0) end
end

GEOM.ring = function(g, emit, V)
  local inner, outer, thetaSeg, phiSeg, thetaStart, thetaLength = unpack(g.p, 1, 6)
  thetaSeg = math.max(3, thetaSeg); phiSeg = math.max(1, phiSeg)
  if not emit then
    local radius = inner
    local step = (outer - inner) / phiSeg
    for _ = 0, floor(phiSeg) do
      for i = 0, floor(thetaSeg) do
        local seg = thetaStart + i / thetaSeg * thetaLength
        V(radius * cos(seg), radius * sin(seg), 0.0)
      end
      radius = radius + step
    end
    return
  end
  local ts = floor(thetaSeg)
  for j = 0, floor(phiSeg) - 1 do
    local lvl = j * (ts + 1)
    for i = 0, ts - 1 do
      local s = i + lvl
      local a, b, c, d = s, s + ts + 1, s + ts + 2, s + 1
      emit(a, b, d); emit(b, c, d)
    end
  end
end

GEOM.lathe = function(g, emit, V)
  local points, segments, phiStart, phiLength = unpack(g.p, 1, 4)
  segments = floor(segments)
  phiLength = math.max(0, math.min(math.pi * 2, phiLength))
  local np = floor(points.n)
  if not emit then
    local inv = 1.0 / segments
    for i = 0, segments do
      local phi = phiStart + i * inv * phiLength
      local s, c = sin(phi), cos(phi)
      for j = 0, np - 1 do
        local p = points[j]
        V(p.x * s, p.y, p.x * c)
      end
    end
    return
  end
  for i = 0, segments - 1 do
    for j = 0, np - 2 do
      local base = j + i * np
      local a, b, c, d = base, base + np, base + np + 1, base + 1
      emit(a, b, d); emit(c, d, b)
    end
  end
end

local PI2 = math.pi * 2
local function geomclass(name, kind, pnames, defaults, map)
  local def = defclass(name, "BufferGeometry", nil)
  def.pnames = pnames
  THREE[name].new = function(a)
    local p = {}
    for i = 1, #defaults do
      local v = a[i]
      if v == nil then v = defaults[i] end
      p[i] = v
    end
    local g = new_geom(kind, map and map(p) or p, def)
    if map then g.args = p end
    return g
  end
end
geomclass("BoxGeometry", "box", { "width", "height", "depth", "widthSegments", "heightSegments", "depthSegments" },
  { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 })
geomclass("CylinderGeometry", "cylinder",
  { "radiusTop", "radiusBottom", "height", "radialSegments", "heightSegments", "openEnded", "thetaStart", "thetaLength" },
  { 1.0, 1.0, 1.0, 32.0, 1.0, false, 0.0, PI2 })
geomclass("ConeGeometry", "cylinder",
  { "radius", "height", "radialSegments", "heightSegments", "openEnded", "thetaStart", "thetaLength" },
  { 1.0, 1.0, 32.0, 1.0, false, 0.0, PI2 },
  function(p) return { 0.0, p[1], p[2], p[3], p[4], p[5], p[6], p[7] } end)
geomclass("SphereGeometry", "sphere",
  { "radius", "widthSegments", "heightSegments", "phiStart", "phiLength", "thetaStart", "thetaLength" },
  { 1.0, 32.0, 16.0, 0.0, PI2, 0.0, math.pi })
geomclass("TorusGeometry", "torus", { "radius", "tube", "radialSegments", "tubularSegments", "arc" },
  { 1.0, 0.4, 12.0, 48.0, PI2 })
geomclass("PlaneGeometry", "plane", { "width", "height", "widthSegments", "heightSegments" }, { 1.0, 1.0, 1.0, 1.0 })
geomclass("CircleGeometry", "circle", { "radius", "segments", "thetaStart", "thetaLength" }, { 1.0, 32.0, 0.0, PI2 })
geomclass("RingGeometry", "ring", { "innerRadius", "outerRadius", "thetaSegments", "phiSegments", "thetaStart", "thetaLength" },
  { 0.5, 1.0, 32.0, 1.0, 0.0, PI2 })
geomclass("LatheGeometry", "lathe", { "points", "segments", "phiStart", "phiLength" }, { false, 12.0, 0.0, PI2 },
  function(p)
    if not p[1] then p[1] = new_arr({ vec2(0.0, -0.5), vec2(0.5, 0.0), vec2(0.0, 0.5) }, 3) end
    return p
  end)
for _, nm in ipairs({ "CapsuleGeometry", "TubeGeometry", "ExtrudeGeometry", "ShapeGeometry", "TorusKnotGeometry",
  "IcosahedronGeometry", "OctahedronGeometry", "TetrahedronGeometry", "DodecahedronGeometry", "PolyhedronGeometry",
  "TextGeometry", "EdgesGeometry", "WireframeGeometry" }) do
  if not THREE[nm] then
    defclass(nm, "BufferGeometry", nil)
    THREE[nm].new = function() error("threejs-scene: THREE." .. nm .. " is not supported by this library") end
  end
end

-- Vertex pipeline, vectorised. A geometry's vertices are produced as one flat
-- array {x1, y1, z1, x2, ...}; float32 rounding goes through string.pack /
-- string.unpack ("f" is a C float store, round-to-nearest-even, identical to
-- f32() for every finite float32-range value) 40 vertices per call, and each
-- matrix is applied in one tight loop. The arithmetic and rounding steps are
-- exactly those of the per-vertex path (three.js applyMatrix4 on a
-- Float32BufferAttribute: round after the generator and after every matrix),
-- so the output is bit-identical; only the interpreter overhead is gone.
local tmove = table.move
local RF = {}
local function rfmt(n) local f = RF[n]; if not f then f = "<" .. string.rep("f", n); RF[n] = f end; return f end
local RCH = 120
local function round_flat(P, n)
  local F, i = rfmt(RCH), 1
  while i + RCH - 1 <= n do
    tmove({ sunpack(F, spack(F, unpack(P, i, i + RCH - 1))) }, 1, RCH, i, P)
    i = i + RCH
  end
  if i <= n then
    local k = n - i + 1
    local f = rfmt(k)
    tmove({ sunpack(f, spack(f, unpack(P, i, n))) }, 1, k, i, P)
  end
end
M.round_flat = round_flat

-- D[1..n] = e * S[1..n] (column-major 4x4, projective when e's last row is
-- not 0 0 0 1), then rounded to float32. S and D may be the same table.
local function transform(e, S, n, D)
  local e1, e2, e3, e4, e5, e6, e7, e8, e9, e10, e11, e12, e13, e14, e15, e16 = unpack(e, 1, 16)
  if e4 == 0 and e8 == 0 and e12 == 0 and e16 == 1 then
    for i = 1, n, 3 do
      local x, y, z = S[i], S[i + 1], S[i + 2]
      D[i] = e1 * x + e5 * y + e9 * z + e13
      D[i + 1] = e2 * x + e6 * y + e10 * z + e14
      D[i + 2] = e3 * x + e7 * y + e11 * z + e15
    end
  else
    for i = 1, n, 3 do
      local x, y, z = S[i], S[i + 1], S[i + 2]
      local w = 1 / (e4 * x + e8 * y + e12 * z + e16)
      D[i] = (e1 * x + e5 * y + e9 * z + e13) * w
      D[i + 1] = (e2 * x + e6 * y + e10 * z + e14) * w
      D[i + 2] = (e3 * x + e7 * y + e11 * z + e15) * w
    end
  end
  round_flat(D, n)
end

-- base positions of g (generator + the geometry's own matrices), float32.
-- One-entry cache: the instances of an InstancedMesh and meshes that share a
-- geometry reuse it. Callers must not modify the returned array.
local last_g, last_P, last_k1, last_k2, last_k3 = nil, nil, nil, nil, nil
local NOOPS = {}
local function base_positions(g)
  local ops = rawget(g, "ops") or NOOPS
  if g == last_g and last_k1 == #ops and last_k2 == rawget(g, "user_pos") and last_k3 == ops then return last_P end
  local gen = GEOM[g.kind]
  if not gen then error("threejs-scene: cannot build geometry kind " .. tostring(g.kind)) end
  local P, n = {}, 0
  gen(g, nil, function(x, y, z) P[n + 1] = x; P[n + 2] = y; P[n + 3] = z; n = n + 3 end)
  round_flat(P, n)
  for _, e in ipairs(ops) do transform(e, P, n, P) end
  last_g, last_P, last_k1, last_k2, last_k3 = g, P, #ops, rawget(g, "user_pos"), ops
  return P
end

-- M.positions(g, extra) -> P, n: every vertex of g in three.js order,
-- float32, through the geometry's matrices and then the matrices in `extra`
-- (matrixWorld, the axis conversion), rounded after each. P is a flat array
-- of 3 * n numbers; do not modify it when `extra` is empty (it is shared).
-- consume = true transforms the cached base array in place (saves a copy
-- when this is the geometry's last use).
function M.positions(g, extra, consume)
  local P = base_positions(g)
  local n = #P
  if extra and #extra > 0 then
    local D = P
    if consume then last_g, last_P = nil, nil else D = {} end
    transform(extra[1], P, n, D)
    for c = 2, #extra do transform(extra[c], D, n, D) end
    P = D
  end
  return P, n // 3
end

-- M.stream(g, extra, out): calls out(x, y, z) per vertex (see M.positions).
function M.stream(g, extra, out)
  local P, n = M.positions(g, extra)
  for i = 1, 3 * n, 3 do out(P[i], P[i + 1], P[i + 2]) end
end

-- M.build(g, extra) -> flat list {x1, y1, z1, x2, ...} (a fresh copy)
function M.build(g, extra)
  local P, n = M.positions(g, extra)
  return tmove(P, 1, 3 * n, 1, {})
end

-- M.pack(g, extra) -> packed, n: the same vertices as little-endian float32
-- triples in one string (12 bytes per vertex instead of 48 in a Lua table);
-- vertex k (0-based) is string.unpack("<fff", packed, 12 * k + 1).
local function pack_flat(P, m)
  local chunks, F, i = {}, rfmt(RCH), 1
  while i + RCH - 1 <= m do chunks[#chunks + 1] = spack(F, unpack(P, i, i + RCH - 1)); i = i + RCH end
  if i <= m then chunks[#chunks + 1] = spack(rfmt(m - i + 1), unpack(P, i, m)) end
  return concat(chunks)
end
local function unpack_flat(packed, n)
  local P, F, i, m = {}, rfmt(RCH), 1, 3 * n
  while i + RCH - 1 <= m do tmove({ sunpack(F, packed, 4 * i - 3) }, 1, RCH, i, P); i = i + RCH end
  if i <= m then tmove({ sunpack(rfmt(m - i + 1), packed, 4 * i - 3) }, 1, m - i + 1, i, P) end
  return P
end
function M.pack(g, extra)
  local P, n = M.positions(g, extra)
  return pack_flat(P, 3 * n), n
end

-- M.faces(g, emit): the triangles of g as 0-based vertex indices emit(a, b, c)
function M.faces(g, emit) GEOM[g.kind](g, emit) end
-- M.face_pack(g) -> the triangles as a string of little-endian uint32
-- 0-based indices a1 b1 c1 a2 ... (4 bytes an index where a Lua table takes
-- 16; one-entry cache). M.face_list(g) -> the same as a flat Lua array.
local IFMT = {}
local function ifmt(n) local f = IFMT[n]; if not f then f = "<" .. string.rep("I4", n); IFMT[n] = f end; return f end
local function pack_ints(F, m)
  local chunks, i = {}, 1
  while i + 119 <= m do chunks[#chunks + 1] = spack(ifmt(120), unpack(F, i, i + 119)); i = i + 120 end
  if i <= m then chunks[#chunks + 1] = spack(ifmt(m - i + 1), unpack(F, i, m)) end
  return concat(chunks)
end
local last_fg, last_F, last_fk1, last_fk2 = nil, nil, nil, nil
function M.face_pack(g)
  if g == last_fg and last_fk1 == rawget(g, "user_index") and last_fk2 == rawget(g, "user_pos") then return last_F end
  local chunks, F, m = {}, {}, 0
  GEOM[g.kind](g, function(a, b, c)
    F[m + 1] = a; F[m + 2] = b; F[m + 3] = c; m = m + 3
    if m == 120 then chunks[#chunks + 1] = spack(ifmt(120), unpack(F, 1, 120)); m = 0 end
  end)
  if m > 0 then chunks[#chunks + 1] = spack(ifmt(m), unpack(F, 1, m)) end
  local Fs = concat(chunks)
  last_fg, last_F, last_fk1, last_fk2 = g, Fs, rawget(g, "user_index"), rawget(g, "user_pos")
  return Fs
end
function M.face_list(g)
  local Fs, F, i, m = M.face_pack(g), {}, 1, nil
  m = #Fs // 4
  while i <= m do
    local k = math.min(120, m - i + 1)
    tmove({ sunpack(ifmt(k), Fs, 4 * i - 3) }, 1, k, i, F)
    i = i + k
  end
  return F
end

-- ======================================================================
-- 3. module evaluation
-- ======================================================================
local function three_namespace()
  local ns = { __k = "ns", p = {} }
  for k, v in pairs(THREE) do ns.p[k] = v end
  return ns
end

-- M.run_module(src, opts) -> exports table (Lua table name -> JS value)
function M.run_module(src, opts)
  opts = opts or {}
  local ast = parse_program(src)
  collectgarbage("collect")          -- the token arrays are garbage now
  local genv = new_env(nil, nil)
  for k, v in pairs(make_builtins()) do genv.v[k] = v end
  genv.v.globalThis = { __k = "ns", p = genv.v }
  local ns = three_namespace()
  genv.exports = {}
  for _, s in ipairs(ast) do
    if s.t == "import" then
      local from = s.from or ""
      local modns
      if from == "three" or from:match("three%.module") or from:match("/three$") then modns = ns
      else
        modns = { __k = "ns", p = {} }
        setmetatable(modns.p, { __index = function(_, k)
          return function() error("threejs-scene: import '" .. tostring(k) .. "' from '" .. from .. "' is not supported") end
        end })
      end
      if s.ns then declare(genv, s.ns, modns) end
      if s.default then declare(genv, s.default, modns) end
      for _, nm in ipairs(s.names) do declare(genv, nm[2], modns.p[nm[1]]) end
    end
  end
  genv.v.THREE = genv.v.THREE or ns
  local sig = exec_block(ast, genv)
  for _, s in ipairs(ast) do
    if s.export then
      if s.t == "fundecl" then genv.exports[s.export == "default" and "default" or s.name] = lookup(genv, s.name)
        if s.export == "default" then genv.exports[s.name] = lookup(genv, s.name) end
      elseif s.t == "var" then
        for _, d in ipairs(s.decls) do if d.pat.t == "id" then genv.exports[d.pat.name] = lookup(genv, d.pat.name) end end
      end
    end
  end
  -- scripts without exports: top-level functions are candidates too
  for _, s in ipairs(ast) do
    if s.t == "fundecl" and genv.exports[s.name] == nil then genv.exports["~" .. s.name] = lookup(genv, s.name) end
  end
  return genv.exports
end

-- M.load_scene(src, opts) -> root Object3D. Calls opts.entry (default
-- "createScene"; else the default export, else the first exported function
-- that returns an Object3D), then updates world matrices.
function M.load_scene(src, opts)
  opts = opts or {}
  local ex = M.run_module(src, opts)
  local order = {}
  if opts.entry then order[#order + 1] = opts.entry end
  for _, k in ipairs({ "createScene", "default", "createObject", "buildScene", "create", "main" }) do order[#order + 1] = k end
  for i = 1, #order do order[#order + 1] = "~" .. order[i] end
  local names = {}
  for k in pairs(ex) do names[#names + 1] = k end
  table.sort(names)
  for _, k in ipairs(names) do order[#order + 1] = k end
  local root, entry
  for _, k in ipairs(order) do
    local f = ex[k]
    if type(f) == "table" and f.__k == "fn" then
      local r = call(f, nil, { n = 0 })
      if isobj(r) then root, entry = r, k; break end
    elseif isobj(f) then root, entry = f, k; break end
  end
  ex = nil
  if not root then error("threejs-scene: no exported function returned an Object3D") end
  om.updateMatrixWorld(root, { true })
  collectgarbage("collect")     -- the AST and the interpreter's environments are garbage now
  return root, entry
end

function M.update_world(root) om.updateMatrixWorld(root, { true }) end

-- ======================================================================
-- 4. scene graph queries and OBJ export
-- ======================================================================
local function children(o) local ch, t = kids(o), {}; for i = 0, ch.n - 1 do t[i + 1] = ch[i] end; return t end
M.children = children

function M.traverse(o, f, depth)
  depth = depth or 0
  f(o, depth)
  for _, c in ipairs(children(o)) do M.traverse(c, f, depth + 1) end
end

local function is_part(o) return o.cls.F_group == true and type(o.name) == "string" and o.name ~= "" end
M.is_part = is_part

-- the mesh's instances as world matrices (column-major 1..16)
function M.instance_matrices(mesh)
  local w = world_e(mesh)
  if not mesh.cls.F_inst then return { w } end
  local out = {}
  for i = 1, floor(mesh.count) do
    local r = {}
    mul16(r, w, mesh.instances[i])
    out[i] = r
  end
  return out
end

-- M.tree(root) -> nested summary {name,type,children}: for inspection/reporting
function M.tree(root)
  local function node(o)
    local t = { name = o.name, type = o.cls.name, children = {} }
    if o.cls.F_mesh then t.geometry = o.geometry and getprop(o.geometry, "type") end
    for _, c in ipairs(children(o)) do t.children[#t.children + 1] = node(c) end
    return t
  end
  return node(root)
end

-- M.meshes(root) -> every Mesh/InstancedMesh in traversal (pre-)order
function M.meshes(root)
  local out = {}
  M.traverse(root, function(o) if o.cls.F_mesh then out[#out + 1] = o end end)
  return out
end

-- M.parts(root, opts) -> sorted list of {name=, group=, meshes={...}}.
-- Parts are named THREE.Group nodes; each mesh belongs to its nearest named
-- group ancestor; nested named groups are separate parts; empty parts are
-- skipped. opts.include_root=false drops the root group (default: kept if it
-- owns meshes directly).
function M.parts(root, opts)
  opts = opts or {}
  local map, list = {}, {}
  M.traverse(root, function(o)
    if is_part(o) and not (opts.include_root == false and o == root) and not map[o.name] then
      map[o.name] = { name = o.name, group = o, meshes = {} }
      list[#list + 1] = map[o.name]
    end
  end)
  M.traverse(root, function(o)
    if o.cls.F_mesh then
      local p = o.parent
      while p ~= NULL and not (is_part(p) and map[p.name] and map[p.name].group == p) do p = p.parent end
      if p ~= NULL then local e = map[p.name]; e.meshes[#e.meshes + 1] = o end
    end
  end)
  local out = {}
  for _, e in ipairs(list) do if #e.meshes > 0 then out[#out + 1] = e end end
  table.sort(out, function(a, b) return a.name < b.name end)
  return out
end

local AXIS_ZUP = nil
local function axis_matrix()
  if not AXIS_ZUP then AXIS_ZUP = mm.makeRotationX(mat4(), { -math.pi / 2 }).e end
  return AXIS_ZUP
end
M.axis_matrix = axis_matrix

-- M.bake(mesh, opts, instance) -> packed, n: world-space float32 vertices
-- (see M.pack) of one instance (default 1) of a mesh: the geometry's own
-- matrices, then matrixWorld (times instanceMatrix for an InstancedMesh),
-- then, with opts.axis = "zup", the Y-up -> Z-up rotation (-90 deg about X).
-- Triangles come from M.faces(mesh.geometry, emit).
function M.bake(mesh, opts, instance)
  opts = opts or {}
  local extra = { M.instance_matrices(mesh)[instance or 1] }
  if opts.axis == "zup" then extra[2] = axis_matrix() end
  return M.pack(mesh.geometry, extra)
end
function M.instance_count(mesh) return mesh.cls.F_inst and floor(mesh.count) or 1 end

-- ----------------------------------------------------------------------
-- OBJ text. Vertices are printed with 9 significant digits ("%.9g"), which
-- reproduces a float32 exactly; string.format runs over 40 vertices (or 40
-- faces) per call, which gives the same text as one call per line. Text goes
-- to sinks that write a file in pieces of about 32 KB: every storage call
-- opens the file, and a mesh can be several hundred KB of text.
-- ----------------------------------------------------------------------
local FLUSH = 65536
local IO = { calls = 0, ms = 0 }       -- storage calls made by sinks and their time (run budget)
local GC = { limit = nil }             -- heap size (KB) above which a flush collects (set by the exporters)
-- M.sink(path, opts) -> S: S.put(str), S.flush(), S.close(); opts.append
-- continues an existing file of opts.bytes bytes; S.bytes counts the file.
local function sink(path, opts)
  opts = opts or {}
  local S = { path = path, bytes = opts.bytes or 0, started = opts.append == true, n = 0, size = 0 }
  local buf = {}
  function S.flush()
    if S.n == 0 then return end
    local s = concat(buf, "", 1, S.n)
    for i = 1, S.n do buf[i] = nil end
    S.n, S.size = 0, 0
    local t = timer.now_ms()
    if S.started then assert(storage.append(path, s)) else assert(storage.write(path, s)); S.started = true end
    IO.calls, IO.ms = IO.calls + 1, IO.ms + timer.now_ms() - t
    S.bytes = S.bytes + #s
    s = nil
    if GC.limit and collectgarbage("count") > GC.limit then collectgarbage("collect") end
  end
  function S.put(s)
    local n = S.n + 1
    buf[n] = s; S.n = n; S.size = S.size + #s
    if S.size >= FLUSH then S.flush() end
  end
  function S.close()
    S.flush()
    if not S.started then
      local t = timer.now_ms()
      assert(storage.write(path, "")); S.started = true
      IO.calls, IO.ms = IO.calls + 1, IO.ms + timer.now_ms() - t
    end
  end
  return S
end
M.sink = sink

local VL, FL = "v %.9g %.9g %.9g\n", "f %d %d %d\n"
local VL40, FL40 = VL:rep(40), FL:rep(40)
local function put_all(sinks, s) for i = 1, #sinks do sinks[i].put(s) end end
-- face lines to one sink: indexed (Fs = packed 0-based indices, printed +
-- base + 1) or, with Fs == nil, the sequential triangles base+1 .. base+m
local seq0_m, seq0_text                -- sequential faces from 1 (every part file): last one kept
local function ftext(S, Fs, m, base)
  if not Fs and base == 0 and m == seq0_m then S.put(seq0_text); return end
  local A, i = {}, 1
  local pieces = (not Fs and base == 0) and {} or nil
  while i <= m do
    local j = i + 119; if j > m then j = m end
    local k = 0
    if Fs then
      local idx = { sunpack(ifmt(j - i + 1), Fs, 4 * i - 3) }
      for q = 1, j - i + 1 do A[q] = idx[q] + base + 1 end
      k = j - i + 1
    else for q = i, j do k = k + 1; A[k] = base + q end end
    local t = fmt(k == 120 and FL40 or FL:rep(k // 3), unpack(A, 1, k))
    if pieces then pieces[#pieces + 1] = t else S.put(t) end
    i = j + 1
  end
  if pieces then seq0_m, seq0_text = m, concat(pieces); S.put(seq0_text) end
end

-- One mesh instance as OBJ text to each sink (the same vertex text; faces
-- offset by bases[i], the vertex count already in that file). P, n:
-- positions; Fs: packed face list (M.face_pack). Returns the vertices and
-- faces written.
local function mesh_text(sinks, bases, name, P, n, Fs, indexed)
  if name and name ~= "" then put_all(sinks, "o " .. name .. "\n") end
  local m = #Fs // 4
  if indexed then
    local i, mm3 = 1, 3 * n
    while i + 119 <= mm3 do put_all(sinks, fmt(VL40, unpack(P, i, i + 119))); i = i + 120 end
    if i <= mm3 then put_all(sinks, fmt(VL:rep((mm3 - i + 1) // 3), unpack(P, i, mm3))) end
    for s = 1, #sinks do ftext(sinks[s], Fs, m, bases[s]) end
    return n, m // 3
  end
  -- expanded triangle list: each vertex formatted once, then one line per corner
  local V, k = {}, 0
  for i = 1, 3 * n, 3 do k = k + 1; V[k] = fmt(VL, P[i], P[i + 1], P[i + 2]) end
  local C, q = {}, 1
  while q <= m do
    local k = math.min(120, m - q + 1)
    local idx = { sunpack(ifmt(k), Fs, 4 * q - 3) }
    for r = 1, k do C[r] = V[idx[r] + 1] end
    put_all(sinks, concat(C, "", 1, k))
    q = q + k
  end
  V, C = nil, nil
  for s = 1, #sinks do ftext(sinks[s], nil, m, bases[s]) end
  return m, m // 3
end

-- Streaming OBJ writer: W = M.obj_writer(path, opts);
-- W.mesh(name, packed, n, geom) with (packed, n) from M.bake/M.pack and the
-- triangles from geom; W.close() -> {vertices=, faces=, path=}.
-- opts.indexed (default true) writes each vertex once and indexed faces;
-- opts.indexed = false writes the expanded triangle list (three vertices per
-- triangle, as BufferGeometry.toNonIndexed). opts.append / vertex_offset
-- continue an existing file.
function M.obj_writer(path, opts)
  opts = opts or {}
  local W = { nv = opts.vertex_offset or 0, nf = 0, path = path }
  local S = sink(path, opts)
  local sinks = { S }
  local indexed = opts.indexed ~= false
  if not S.started and opts.header then S.put("# " .. opts.header .. "\n") end
  function W.mesh_flat(name, P, n, F)
    if type(F) == "table" then F = pack_ints(F, #F) end
    local nv, nf = mesh_text(sinks, { W.nv }, name, P, n, F, indexed)
    W.nv = W.nv + nv; W.nf = W.nf + nf
  end
  function W.mesh(name, packed, n, geom)
    W.mesh_flat(name, unpack_flat(packed, n), n, M.face_pack(geom))
  end
  function W.close()
    S.close()
    return { vertices = W.nv, faces = W.nf, path = path }
  end
  return W
end

-- ----------------------------------------------------------------------
-- Mesh descriptors: what the exporters need from a scene, without the
-- scene. {name, g = {kind, p, ops, user_pos, user_index}, mp = the world
-- matrix of each instance, packed as 16 doubles}. The interpreted scene costs most of a run on
-- the MCU, so the resumable exporters build these once and keep them in
-- /spiffs/work/threejs-scene/ for the following runs.
-- ----------------------------------------------------------------------
local function geom_desc(g)
  return { kind = g.kind, p = g.p, ops = rawget(g, "ops"), user_pos = rawget(g, "user_pos"),
           user_index = rawget(g, "user_index") }
end
local M16 = "<" .. string.rep("d", 16)
-- the instance matrices of a descriptor (packed as 16 doubles each in d.mp)
local function mats_of(d)
  if d.mats then return d.mats end
  local out = {}
  for k = 1, #d.mp // 128 do out[k] = { sunpack(M16, d.mp, 128 * k - 127) }; out[k][17] = nil end
  return out
end
local function ninst(d) return d.mats and #d.mats or #d.mp // 128 end
-- M.describe(root, opts) -> {meshes = {desc...} (traversal order),
-- parts = {{name, meshes = {mesh index...}}...} (as M.parts)}
function M.describe(root, opts)
  -- world matrices as world_e computes them, each ancestor's once
  local wc = {}
  local function wm(o)
    local w = wc[o]
    if w then return w end
    local l = local_e(o)
    if o.parent == NULL then w = l else w = {}; mul16(w, wm(o.parent), l) end
    wc[o] = w
    return w
  end
  local function inst_mats(mesh)
    local w = wm(mesh)
    if not mesh.cls.F_inst then return { w } end
    local out = {}
    for i = 1, floor(mesh.count) do local r = {}; mul16(r, w, mesh.instances[i]); out[i] = r end
    return out
  end
  local list, index, gd = M.meshes(root), {}, {}
  local meshes = {}
  for i, mesh in ipairs(list) do
    index[mesh] = i
    local g = mesh.geometry
    if not gd[g] then gd[g] = geom_desc(g) end
    local mp = {}
    for k, m in ipairs(inst_mats(mesh)) do mp[k] = spack(M16, unpack(m, 1, 16)) end
    meshes[i] = { name = mesh.name, g = gd[g], mp = concat(mp) }
  end
  local parts = {}
  for _, p in ipairs(M.parts(root, opts)) do
    local ids = {}
    for k, mesh in ipairs(p.meshes) do ids[k] = index[mesh] end
    parts[#parts + 1] = { name = p.name, meshes = ids }
  end
  return { meshes = meshes, parts = parts }
end

-- compact binary serialisation (exact doubles, integer/float kept, shared
-- tables written once; NULL/undefined kept; class links dropped)
local function ser(v, out, seen)
  local t = type(v)
  if v == nil then out[#out + 1] = "z"
  elseif v == NULL then out[#out + 1] = "N"
  elseif v == UNDEF then out[#out + 1] = "U"
  elseif t == "boolean" then out[#out + 1] = v and "T" or "F"
  elseif t == "number" then
    if math.type(v) == "integer" then out[#out + 1] = spack("<c1j", "i", v) else out[#out + 1] = spack("<c1d", "d", v) end
  elseif t == "string" then out[#out + 1] = spack("<c1s4", "s", v)
  elseif t == "table" then
    if seen[v] then out[#out + 1] = spack("<c1I4", "r", seen[v]); return end
    seen.n = seen.n + 1; seen[v] = seen.n
    local n = #v
    -- a plain array of numbers/booleans: one type string and one pack
    if n > 0 and next(v, n) == nil and next(v) ~= nil then
      local tc, vals, nv, ok = {}, {}, 0, true
      for i = 1, n do
        local x = v[i]
        local mt = math.type(x)
        if mt == "float" then tc[i] = "d"; nv = nv + 1; vals[nv] = x
        elseif mt == "integer" then tc[i] = "j"; nv = nv + 1; vals[nv] = x
        elseif x == true then tc[i] = "T" elseif x == false then tc[i] = "F"
        else ok = false; break end
      end
      local cnt = 0
      for _ in pairs(v) do cnt = cnt + 1 end
      if ok and cnt == n and n <= 200 then
        local types = concat(tc)
        out[#out + 1] = spack("<c1s4", "A", types)
        if nv > 0 then out[#out + 1] = spack("<" .. types:gsub("[TF]", ""), unpack(vals, 1, nv)) end
        return
      end
    end
    local keys = {}
    for k, x in pairs(v) do
      if not (math.type(k) == "integer" and k >= 1 and k <= n) and k ~= "cls" and type(x) ~= "function" then keys[#keys + 1] = k end
    end
    out[#out + 1] = spack("<c1I4I4", "t", n, #keys)
    local i = 1
    while i <= n do                         -- runs of plain floats go 60 at a time
      local j, allf = i + 59, true
      if j > n then j = n end
      for q = i, j do if math.type(v[q]) ~= "float" then allf = false; break end end
      if allf then
        out[#out + 1] = spack("<c1I4", "D", j - i + 1)
        out[#out + 1] = spack("<" .. string.rep("d", j - i + 1), unpack(v, i, j))
      else
        for q = i, j do ser(v[q], out, seen) end
      end
      i = j + 1
    end
    for _, k in ipairs(keys) do ser(k, out, seen); ser(v[k], out, seen) end
  else error("threejs-scene: cannot cache a " .. t) end
end
local function deser(s, pos, refs)
  local tag = s:sub(pos, pos); pos = pos + 1
  if tag == "z" then return nil, pos
  elseif tag == "N" then return NULL, pos
  elseif tag == "U" then return UNDEF, pos
  elseif tag == "T" then return true, pos
  elseif tag == "F" then return false, pos
  elseif tag == "i" then return sunpack("<j", s, pos)
  elseif tag == "d" then return sunpack("<d", s, pos)
  elseif tag == "s" then return sunpack("<s4", s, pos)
  elseif tag == "r" then local id; id, pos = sunpack("<I4", s, pos); return refs[id], pos
  elseif tag == "A" then
    local types; types, pos = sunpack("<s4", s, pos)
    local v = {}
    refs[#refs + 1] = v
    local f = types:gsub("[TF]", "")
    local vals = { n = 0 }
    if #f > 0 then vals = { sunpack("<" .. f, s, pos) }; pos = vals[#f + 1] end
    local q = 0
    for i = 1, #types do
      local c = types:byte(i)
      if c == 84 then v[i] = true elseif c == 70 then v[i] = false else q = q + 1; v[i] = vals[q] end
    end
    return v, pos
  elseif tag == "t" then
    local n, nk; n, nk, pos = sunpack("<I4I4", s, pos)
    local v = {}
    refs[#refs + 1] = v
    local i = 1
    while i <= n do
      if s:sub(pos, pos) == "D" then
        local c; c, pos = sunpack("<I4", s, pos + 1)
        local vals = { sunpack("<" .. string.rep("d", c), s, pos) }
        pos = vals[c + 1]
        tmove(vals, 1, c, i, v)
        i = i + c
      else
        v[i], pos = deser(s, pos, refs); i = i + 1
      end
    end
    for _ = 1, nk do
      local k, x
      k, pos = deser(s, pos, refs); x, pos = deser(s, pos, refs)
      v[k] = x
    end
    return v, pos
  end
  error("threejs-scene: corrupt cache (tag " .. tag .. " at " .. (pos - 1) .. ")")
end
function M.serialize(v) local out = {}; ser(v, out, { n = 0 }); return concat(out) end
function M.deserialize(s) return (deser(s, 1, {})) end
local function save(path, v) return storage.write(path, M.serialize(v)) end
local function load_bin(path)
  if not storage.exists(path) then return nil end
  local s = storage.read(path)
  if not s or #s == 0 then return nil end
  local ok, v = pcall(M.deserialize, s)
  if ok then return v end
  return nil
end

local WORK = "/spiffs/work/threejs-scene"
-- the cache key is the options plus the source text itself: comparing two
-- strings is one memcmp, where a checksum would be a Lua loop over every byte
local function src_key(src, extra) return (extra or "") .. "\0" .. src end

-- scene descriptors for a source file, from the cache when it matches the
-- source; otherwise interpreted now (and saved when opts.cache ~= false).
-- Returns desc, from_cache, key.
local function source_key(src_path, opts)
  collectgarbage("collect")      -- loading the library leaves its compiler garbage behind
  local src = storage.read(src_path)
  if not src then error("threejs-scene: cannot read " .. tostring(src_path)) end
  return src, src_key(src, (opts.entry or "") .. "|" .. tostring(opts.include_root))
end
-- the scene cache on flash: columns instead of one record per mesh (names
-- joined, geometry indices and instance counts packed), which reads back in
-- a fraction of the time
local function desc_save(path, desc, key)
  local gl, gi, names, counts, mps = {}, {}, {}, {}, {}
  local gidx = {}
  for i, d in ipairs(desc.meshes) do
    if not gidx[d.g] then gl[#gl + 1] = d.g; gidx[d.g] = #gl end
    gi[i] = gidx[d.g]; names[i] = tostring(d.name); counts[i] = ninst(d); mps[i] = d.mp
  end
  local parts = {}
  for i, p in ipairs(desc.parts) do parts[i] = { p.name, pack_ints(p.meshes, #p.meshes) } end
  return save(path, { key = key, n = #desc.meshes, names = concat(names, "\0"), gi = pack_ints(gi, #gi),
                      counts = pack_ints(counts, #counts), mp = concat(mps), geoms = gl, parts = parts })
end
local function ints(s)
  local F, i, m = {}, 1, #s // 4
  while i <= m do
    local k = math.min(120, m - i + 1)
    tmove({ sunpack(ifmt(k), s, 4 * i - 3) }, 1, k, i, F)
    i = i + k
  end
  return F
end
local function desc_load(path, key)
  local c = load_bin(path)
  if not (c and c.key == key) then return nil end
  local gi, counts, meshes = ints(c.gi), ints(c.counts), {}
  local i, pos, off = 0, 1, 1
  local names = c.names
  while i < c.n do
    i = i + 1
    local e = names:find("\0", pos, true)
    local nm = names:sub(pos, (e or #names + 1) - 1)
    pos = (e or #names) + 1
    meshes[i] = { name = nm, g = c.geoms[gi[i]], mp = c.mp:sub(off, off + 128 * counts[i] - 1) }
    off = off + 128 * counts[i]
  end
  local parts = {}
  for k, p in ipairs(c.parts) do parts[k] = { name = p[1], meshes = ints(p[2]) } end
  return { meshes = meshes, parts = parts }
end

local function scene_from_file(src_path, opts, src, key)
  if not src then src, key = source_key(src_path, opts) end
  local c = desc_load((opts.work_dir or WORK) .. "/scene.bin", key)
  if c then return c, true, key end
  local root = M.load_scene(src, opts)
  src = nil
  local d = M.describe(root, opts)
  root = nil
  collectgarbage("collect")
  -- saved at once: a run cut off later still leaves the next one a cache
  if opts.cache ~= false then desc_save((opts.work_dir or WORK) .. "/scene.bin", d, key) end
  return d, false, key
end
M.scene_from_file = scene_from_file

-- run budget: opts.t_start (timer.now_ms() at the top of the script; else the
-- time the library finished loading, less the load itself), opts.budget_ms
-- (default 20000: the device kills a script at 30 s).
local T_LOADED = timer.now_ms()
local function deadline(opts)
  local t0 = opts.t_start or (T_LOADED - 3000)
  return t0 + (opts.budget_ms or 20000)
end

-- the instances of mesh descriptor d, as f(k, name, P, n, F) calls. The last
-- instance transforms the cached base positions in place (one array per
-- mesh in memory, not two).
local AXIS
local function each_instance(d, opts, names_default, f)
  local F = M.face_pack(d.g)
  local mats = mats_of(d)
  local ni = #mats
  for k, w in ipairs(mats) do
    local extra = { w }
    if opts.axis == "zup" then AXIS = AXIS or axis_matrix(); extra[2] = AXIS end
    local P, n = M.positions(d.g, extra, k == ni)
    local nm
    if names_default then nm = (d.name ~= "" and d.name or "mesh") .. (k > 1 and ("_" .. k) or "")
    else nm = d.name .. (k > 1 and ("_" .. k) or "") end
    f(k, nm, P, n, F)
  end
end
-- vertices a descriptor will write (all instances), for the run budget
local function desc_verts(d) return ninst(d) * (#(base_positions(d.g)) // 3) end

-- M.export_obj(path, meshes, opts) -> {vertices, faces}: the meshes (every
-- instance of an InstancedMesh) merged into one OBJ with world transforms
-- baked, in one go. opts.axis = "zup"; opts.indexed (default true).
-- For a large scene on the device use M.export_file (resumable).
function M.export_obj(path, meshes, opts)
  opts = opts or {}
  local W = M.obj_writer(path, opts)
  for _, mesh in ipairs(meshes) do
    local d = { name = mesh.name, g = mesh.geometry, mats = M.instance_matrices(mesh) }
    each_instance(d, opts, true, function(_, nm, P, n, F) W.mesh_flat(opts.names ~= false and nm or "", P, n, F) end)
  end
  return W.close()
end

-- M.export_scene(root, path, opts): every mesh of the scene in one OBJ.
function M.export_scene(root, path, opts) return M.export_obj(path, M.meshes(root), opts) end

-- Run budget. A unit (one mesh, all instances) costs about
--   cpu_per_vertex * vertices + io_per_call * storage calls,
-- both measured in this run (storage calls are timed by the sinks); the
-- first unit of a run always goes, later ones only if the estimate fits.
local function unit_cost(d, indexed, files)
  local n = desc_verts(d)
  local m = #M.face_pack(d.g) // 4 * ninst(d)     -- corners
  local bytes = indexed and (n * 38 + m * 7) or (m * 38 + m * 7)
  return n, files * (1 + bytes / FLUSH)
end
local EXPORT_GC = { 120, 200 }         -- GC pause / step multiplier while exporting
local function Budget(dl, cached)
  collectgarbage("incremental", EXPORT_GC[1], EXPORT_GC[2])
  collectgarbage("collect")
  -- a large mesh leaves a few hundred KB of text garbage that the
  -- incremental collector would carry into the next one: collect at unit
  -- boundaries once the heap is well above its size at the start
  local gc_limit = collectgarbage("count") + 160
  GC.limit = gc_limit
  local B = { cpu_ms = 0, verts = 0, units = 0 }
  local t1, io0, n0
  -- average rates: the deadline already leaves 10 s to the sandbox limit
  function B.fits(n, calls)
    -- a run that interpreted the scene itself writes nothing more when
    -- little time is left (the cache is saved, the next run continues)
    if B.units == 0 then return cached or timer.now_ms() + 5000 <= dl end
    if B.verts == 0 then return true end
    local io = IO.calls > 0 and IO.ms / IO.calls or 0
    return timer.now_ms() + B.cpu_ms / B.verts * n + io * calls <= dl
  end
  function B.start(n) t1, io0, n0 = timer.now_ms(), IO.ms, n end
  function B.done()
    B.cpu_ms = B.cpu_ms + math.max(0, timer.now_ms() - t1 - (IO.ms - io0))
    B.verts = B.verts + n0
    B.units = B.units + 1
    if collectgarbage("count") > gc_limit then collectgarbage("collect") end
  end
  return B
end

-- M.export_file(src_path, out_path, opts) -> {done, meshes, vertices, faces,
-- next, total, elapsed_ms, cached}: the whole scene of a module file in one
-- OBJ (as export_obj), resumable. Each run writes meshes until the budget
-- (opts.budget_ms, default 20000, counted from opts.t_start) is near, then
-- saves its position in /spiffs/work/threejs-scene/; the scene is
-- interpreted only on the first run and cached there. Run the same script
-- again until done. Starts over when the source, the options or the output
-- file changed.
function M.export_file(src_path, out_path, opts)
  opts = opts or {}
  local dl = deadline(opts)
  local t_in = timer.now_ms()
  local wdir = opts.work_dir or WORK
  local st_path = wdir .. "/obj_state.bin"
  local src, key = source_key(src_path, opts)
  local okey = key .. "|" .. out_path .. "|" .. tostring(opts.axis) .. "|" .. tostring(opts.indexed) .. "|" .. tostring(opts.names)
  local st = opts.restart ~= true and load_bin(st_path) or nil
  if st and (st.key ~= okey or storage.size(out_path) ~= st.bytes) then st = nil end
  local cached = true
  local function result()
    local r = { done = st.done, meshes = st.total, vertices = st.nv, faces = st.nf, next = st.next, total = st.total,
                elapsed_ms = timer.now_ms() - t_in, cached = cached }
    if not st.done then r.note = "not finished: run the same script again" end
    return r
  end
  if st and st.done then return result() end
  local desc
  desc, cached = scene_from_file(src_path, opts, src, key)
  src = nil
  local total = #desc.meshes
  st = st or { key = okey, next = 1, nv = 0, nf = 0, bytes = 0 }
  st.total = total
  local indexed = opts.indexed ~= false
  local S = sink(out_path, { append = st.bytes > 0, bytes = st.bytes })
  local sinks = { S }
  local B = Budget(dl, cached)
  while st.next <= total do
    local d = desc.meshes[st.next]
    local nverts, calls = unit_cost(d, indexed, 1)
    if not B.fits(nverts, calls) then break end
    B.start(nverts)
    each_instance(d, opts, true, function(_, nm, P, n, F)
      local nv, nf = mesh_text(sinks, { st.nv }, opts.names ~= false and nm or "", P, n, F, indexed)
      st.nv = st.nv + nv; st.nf = st.nf + nf
    end)
    st.next = st.next + 1
    B.done()
  end
  S.close()
  st.bytes = S.bytes
  st.done = st.next > total
  save(st_path, st)
  return result()
end

local function safe(s) return (tostring(s):gsub("[^%w%._%-]", "_")) end
M.safe_name = safe

-- M.export_parts(src, opts) -> summary. src is the scene module's path
-- (e.g. "/spiffs/data/object.js"; the scene is interpreted on the first run
-- and cached in /spiffs/work/threejs-scene/) or an already loaded root.
-- For each part (M.parts): each mesh to <parts_dir>/<part>/<mesh name>.obj
-- and all of the part's meshes merged to <links_dir>/<part>.obj (unnamed
-- meshes: mesh_<n>). Resumable: meshes are written in a fixed order until
-- the run budget is near (opts.budget_ms, default 20000 from opts.t_start);
-- the position is saved (opts.state, default /spiffs/work/threejs-scene/
-- parts_state.bin) and the next call continues. A run cut off mid-part by
-- the sandbox redoes that part. summary.done is true once every file is
-- complete. Starts over when the source or options changed or a written
-- file is missing. opts.indexed (default false here: the expanded triangle
-- list, as toNonIndexed), opts.axis ("zup" or nil), opts.include_root.
function M.export_parts(src, opts)
  opts = opts or {}
  local dl = deadline(opts)
  local t_in = timer.now_ms()
  local parts_dir = opts.parts_dir or "/spiffs/output/part_meshes"
  local links_dir = opts.links_dir or "/spiffs/output/links"
  local wdir = opts.work_dir or WORK
  local state_path = opts.state or (wdir .. "/parts_state.bin")
  local key, text, desc
  if type(src) == "string" then text, key = source_key(src, opts)
  else desc = M.describe(src, opts); key = "root:" .. #desc.meshes .. ":" .. #desc.parts end
  local okey = key .. "|" .. parts_dir .. "|" .. links_dir .. "|" .. tostring(opts.axis) .. "|" .. tostring(opts.indexed)
  local st = opts.restart ~= true and load_bin(state_path) or nil
  if st and st.key ~= okey then st = nil end
  -- the last finished part must still be there, else start over
  if st and st.check_link and not (storage.exists(st.check_link) and storage.exists(st.check_file)) then st = nil end
  if st and st.mesh > 1 and storage.size(st.cur_link) ~= st.link_bytes then
    st.mesh, st.link_nv, st.link_bytes = 1, 0, 0       -- a run was cut mid-part: redo that part
  end
  local cached = true
  local function result(written)
    local r = { done = st.done, files_written = written, next = st.meshes_done + 1, total_meshes = st.total,
                parts_done = st.part - 1, total_parts = #st.names, parts = st.names, cached = cached,
                elapsed_ms = timer.now_ms() - t_in }
    if not st.done then r.note = "not finished: run the same script again" end
    return r
  end
  if st and st.done then return result(0) end
  if type(src) == "string" then desc, cached = scene_from_file(src, opts, text, key); text = nil
  else cached = false end
  -- parts in order, each with its meshes and their file names
  local plist, total, names = {}, 0, {}
  for _, p in ipairs(desc.parts) do
    local used, files = {}, {}
    for i, mi in ipairs(p.meshes) do
      local d = desc.meshes[mi]
      local nm = (d.name ~= "" and safe(d.name)) or ("mesh_" .. i)
      if used[nm] then nm = nm .. "_" .. i end
      used[nm] = true
      files[i] = nm
    end
    plist[#plist + 1] = { name = p.name, meshes = p.meshes, files = files, dir = safe(p.name) }
    names[#names + 1] = p.name .. " (" .. #p.meshes .. " meshes)"
    total = total + #p.meshes
  end
  local function link_path(p) return links_dir .. "/" .. p.dir .. ".obj" end
  st = st or { key = okey, part = 1, mesh = 1, link_nv = 0, link_bytes = 0 }
  st.total, st.names = total, names
  local written, B = 0, Budget(dl, cached)
  local indexed = opts.indexed == true
  local stop = false
  while st.part <= #plist and not stop do
    local p = plist[st.part]
    local L = sink(link_path(p), { append = st.link_bytes > 0, bytes = st.link_bytes })
    while st.mesh <= #p.meshes do
      local i = st.mesh
      local d = desc.meshes[p.meshes[i]]
      local nverts, calls = unit_cost(d, indexed, 2)
      if not B.fits(nverts, calls) then stop = true; break end
      B.start(nverts)
      local O = sink(parts_dir .. "/" .. p.dir .. "/" .. p.files[i] .. ".obj")
      local sinks, bases = { O, L }, { 0, 0 }
      each_instance(d, opts, false, function(_, nm, P, n, F)
        bases[2] = st.link_nv
        local nv = mesh_text(sinks, bases, nm, P, n, F, indexed)
        bases[1] = bases[1] + nv
        st.link_nv = st.link_nv + nv
      end)
      O.close()
      st.mesh = i + 1
      written = written + 1
      B.done()
    end
    L.flush()
    st.link_bytes, st.cur_link = L.bytes, L.path
    if not stop then
      L.close()
      st.check_link = L.path
      st.check_file = parts_dir .. "/" .. p.dir .. "/" .. p.files[#p.files] .. ".obj"
      st.part, st.mesh, st.link_nv, st.link_bytes = st.part + 1, 1, 0, 0
    end
  end
  st.done = st.part > #plist
  st.meshes_done = st.mesh - 1
  for q = 1, st.part - 1 do st.meshes_done = st.meshes_done + #plist[q].meshes end
  save(state_path, st)
  return result(written)
end

return M
