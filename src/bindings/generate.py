#!/usr/bin/env python3
"""Turns the WebIDL files of the interfaces that pages see into C++.

usage: generate.py OUTPUT_DIR FILE.idl...

Writes interfaces.h, which declares every function that has to be written by hand
(Interface_member), and interfaces.cc, with the functions that JavaScript calls:
they check `this`, convert the arguments, call the former and convert the result.

Extended attributes beyond those of WebIDL:
  [Cpp=X]              the C++ class of the object, if not the interface's name
  [Reflect], [Reflect=name]   the attribute is that of the element
  [ReflectUrl]         likewise, resolved as a URL
  [Default=5]          for numbers that are reflected
  [Values="a|b", Missing="a", Invalid="b"]   for texts that are one of a few
  [Trusted=HTML]       texts for which the policy of the page may want a TrustedHTML; also
                       Script and ScriptURL
  [Setlike]            on iterables with pairs: going through it gives the values only
  [Svg], [Svg=name]    on attributes such as SVGAnimatedLength: what stands for that attribute of
                       the element. With [Default=], [Values="a|b"], [Axis=x] for what percentages
                       are of, and [Part=1] or [Part=2] of an attribute with two numbers
  [Exposed=Worker]     on interfaces: workers have it too, and with OnlyWorker nobody else has it;
                       [Exposed=Window] on members that workers do not have
  [Exposed=ServiceWorker] on interfaces and members: only where the page may have service workers
                       (see ServiceWorkerClient); elsewhere they are not there at all
  [Exposed=ServiceWorkerInWorker] on interfaces: the same, and in a service worker too
  [Exposed=DedicatedWorker] on interfaces: workers have it, except a service worker, which does not
  [Fields]             on interfaces: attributes of the type `any` are what field() returns
"""

import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

TOKEN = re.compile(r'\s*(?://[^\n]*|/\*.*?\*/|("[^"]*"|-?(?:0x[0-9A-Fa-f]+|\d+(?:\.\d+)?)|[A-Za-z_]\w*|\.\.\.|\S))', re.S)

# The DOM classes that are not Element; what derives from Element is one.
NODES = {"Node": "dom::Node", "Document": "dom::Document", "DocumentType": "dom::DocumentType",
         "DocumentFragment": "dom::DocumentFragment", "CharacterData": "dom::Node", "Text": "dom::Text",
         "Comment": "dom::Comment", "ProcessingInstruction": "dom::ProcessingInstruction", "Element": "dom::Element"}
PLAIN = {"boolean": "bool", "long": "int32_t", "short": "int32_t", "unsigned long": "uint32_t",
         "unsigned short": "uint32_t", "octet": "uint32_t", "double": "double", "unrestricted double": "double", "float": "float",
         "long long": "double", "unsigned long long": "double", "DOMString": "std::string",
         "USVString": "std::string", "ByteString": "std::string"}
CONVERT = {"boolean": "toBool", "long": "toLong", "short": "toShort", "unsigned long": "toUnsignedLong",
           "unsigned short": "toUnsignedShort", "octet": "toOctet", "double": "toFinite",
           "unrestricted double": "toDouble", "float": "toFloat", "long long": "toLongLong", "unsigned long long": "toLongLong",
           "DOMString": "toText", "USVString": "toText", "ByteString": "toByteText"}


@dataclass
class Type:
    name: str
    nullable: bool = False


@dataclass
class Argument:
    type: Type
    name: str
    optional: bool = False
    variadic: bool = False
    default: str = None
    ext: dict = field(default_factory=dict)


@dataclass
class Member:
    kind: str  # attribute, operation, const, constructor, iterable, stringifier
    name: str = ""
    type: Type = None
    args: list = field(default_factory=list)
    ext: dict = field(default_factory=dict)
    static: bool = False
    readonly: bool = False
    value: str = None
    owner: str = ""  # the interface or mixin that it was written in


@dataclass
class Interface:
    name: str
    parent: str = None
    mixin: bool = False
    ext: dict = field(default_factory=dict)
    members: list = field(default_factory=list)
    children: list = field(default_factory=list)
    id: int = 0
    last: int = 0


class Parser:
    def __init__(self, text, where):
        self.tokens = [m.group(1) for m in TOKEN.finditer(text) if m.group(1)]
        self.at = 0
        self.where = where

    def peek(self, offset=0):
        i = self.at + offset
        return self.tokens[i] if i < len(self.tokens) else None

    def next(self):
        self.at += 1
        return self.tokens[self.at - 1]

    def fail(self, what):
        near = " ".join(self.tokens[max(0, self.at - 6):self.at + 6])
        sys.exit(f"{self.where}: {what} near: {near}")

    def expect(self, token):
        if self.at >= len(self.tokens) or self.next() != token:
            self.fail(f"expected {token}")

    def accept(self, token):
        if self.peek() == token:
            self.at += 1
            return True
        return False

    def extended(self):
        out = {}
        if not self.accept("["):
            return out
        while not self.accept("]"):
            name = self.next()
            out[name] = self.next().strip('"') if self.accept("=") else True
            self.accept(",")
        return out

    def type(self):
        name = self.next()
        while name in ("unsigned", "unrestricted") or (name.endswith("long") and self.peek() == "long"):
            name += " " + self.next()
        if name in ("Promise", "sequence"):
            self.expect("<")
            depth = 1
            while depth:
                depth += {"<": 1, ">": -1}.get(self.next(), 0)
            name = "Promise" if name == "Promise" else "any"
        return Type(name, self.accept("?"))

    def arguments(self):
        out = []
        self.expect("(")
        while not self.accept(")"):
            ext = self.extended()
            optional = self.accept("optional")
            t = self.type()
            variadic = self.accept("...")
            a = Argument(t, self.next(), optional, variadic, ext=ext)
            if self.accept("="):
                a.default = self.next()
            out.append(a)
            self.accept(",")
        return out

    def member(self, owner):
        ext = self.extended()
        m = Member("operation", ext=ext, owner=owner)
        if self.accept("constructor"):
            m.kind = "constructor"
            m.args = self.arguments()
        elif self.accept("const"):
            m.kind, m.type, m.name = "const", self.type(), self.next()
            self.expect("=")
            m.value = self.next()
        elif self.accept("iterable"):
            m.kind = "iterable"
            self.expect("<")
            self.type()
            m.value = "pairs" if self.accept(",") else "items"
            while self.next() != ">":
                pass
        else:
            m.static = self.accept("static")
            m.stringifier = self.accept("stringifier")
            m.inherit = self.accept("inherit")
            m.readonly = self.accept("readonly")
            if self.accept("attribute"):
                m.kind, m.type, m.name = "attribute", self.type(), self.next()
            else:
                m.type, m.name = self.type(), self.next()
                m.args = self.arguments()
        self.expect(";")
        return m

    def file(self, interfaces, includes):
        while self.at < len(self.tokens):
            ext = self.extended()
            partial = self.accept("partial")
            if self.accept("interface"):
                mixin = self.accept("mixin")
                name = self.next()
                i = interfaces.get(name)
                if not partial:
                    if i:
                        self.fail(f"{name} is there twice")
                    i = interfaces[name] = Interface(name, mixin=mixin, ext=ext)
                if self.accept(":"):
                    i.parent = self.next()
                self.expect("{")
                while not self.accept("}"):
                    i.members.append(self.member(name))
                self.expect(";")
            else:
                name = self.next()
                self.expect("includes")
                includes.append((name, self.next()))
                self.expect(";")


def capital(s):
    return s[0].upper() + s[1:]


def quoted(s):
    return '"' + s + '"'


class Generator:
    def __init__(self, interfaces):
        self.all = interfaces
        self.header = []
        self.code = []

    def cpp(self, name):
        """The C++ class of an interface."""
        i = self.all[name]
        if name in NODES:
            return NODES[name]
        if "Cpp" in i.ext:
            return i.ext["Cpp"]
        p = i.parent
        while p:
            if p == "Element":
                return "dom::Element"
            p = self.all[p].parent
        return name

    def is_node(self, name):
        return self.cpp(name).startswith("dom::")

    def parameter_type(self, t, optional=False):
        if t.name in PLAIN:
            plain = PLAIN[t.name]
            if t.nullable or optional:
                return f"const std::optional<{plain}>&"
            return "const std::string&" if plain == "std::string" else plain
        if t.name in ("any", "object", "Function", "Promise"):
            return "js::Value"
        if t.name in self.all:
            return self.cpp(t.name) + "*"
        sys.exit(f"unknown type {t.name}")

    def return_type(self, t):
        if t.name == "undefined":
            return "void"
        if t.name in PLAIN:
            return f"std::optional<{PLAIN[t.name]}>" if t.nullable else PLAIN[t.name]
        if t.name in ("any", "object", "Function", "EventHandler", "Promise"):
            return "js::Value"
        return self.parameter_type(t)

    def self_argument(self, m, i):
        # Members of a mixin are the same function for all that include it.
        if m.static:
            return ""
        owner = self.all[m.owner]
        if owner.mixin:
            t = owner.ext.get("Cpp", self.cpp(i.name))
        else:
            t = self.cpp(m.owner)
        return f"{t}& self"

    def declare(self, m, i, name, result, parameters):
        parts = ["Context& c"]
        own = self.self_argument(m, i)
        if own:
            parts.append(own)
        line = f"{result} {name}({', '.join(parts + parameters)});"
        if line not in self.declared:
            self.declared.add(line)
            self.header.append(line)

    def convert(self, a, index, out):
        """Appends the lines that convert an argument; returns the expression for the call."""
        name = f"a{index}"
        value = f"args[{index}]"
        t = a.type
        if t.name in ("any", "object", "Promise"):
            if t.name == "object" and not a.optional:
                out.append(f'if (!{value}.isObject(){" && !" + value + ".isNullish()" if t.nullable else ""}) '
                           f'return vm.throwTypeError("argument {index + 1} is not an object");')
            return value
        if t.name == "Function":
            extra = f" && !{value}.isNullish()" if t.nullable or a.optional else ""
            out.append(f'if (!js::isCallable({value}){extra}) '
                       f'return vm.throwTypeError("argument {index + 1} is not a function");')
            return value
        if "Trusted" in a.ext:
            kind = {"HTML": "Html", "Script": "Script", "ScriptURL": "ScriptUrl"}[a.ext["Trusted"]]
            if "NullToEmpty" in a.ext:
                test = "isNullish" if t.nullable else "isNull"
                value = f"{value}.{test}() ? Value(vm.emptyString()) : {value}"
            out.append(f"TRY(const std::string {name}, trusted(c, {value}, TrustedKind::{kind}, {quoted(self.sink)}));")
            return name
        if t.name in PLAIN:
            plain = PLAIN[t.name]
            call = f"{CONVERT[t.name]}(vm, {value})"
            if "EnforceRange" in a.ext:
                call = f"{'toLongLongInRange' if plain == 'double' else 'toLongInRange'}(vm, {value})"
            if "NullToEmpty" in a.ext:
                call = f"{value}.isNull() ? std::string() : {call}"
            empty = ("isNullish" if t.nullable else "isUndefined") if a.optional else "isNullish"
            if a.optional and a.default is not None:
                default = a.default
                if default == "null":
                    default = "std::nullopt"
                elif plain == "std::string":
                    default = f"std::string({default})"
                result = f"std::optional<{plain}>" if t.nullable else plain
                null = f"{value}.isNull() ? {result}() : " if t.nullable else ""
                out.append(f"TRY(const {result} {name}, {value}.isUndefined() ? {result}({default}) : {null}{result}({call}));")
            elif t.nullable or a.optional:
                out.append(f"TRY(const std::optional<{plain}> {name}, {value}.{empty}() ? std::optional<{plain}>() "
                           f": std::optional<{plain}>({call}));")
            else:
                out.append(f"TRY(const {plain} {name}, {call});")
            return name
        cls = self.cpp(t.name)
        out.append(f"auto* const {name} = static_cast<{cls}*>(native(c, {value}, Id::{t.name}));")
        allowed = f" && !{value}.isNullish()" if t.nullable or a.optional else ""
        out.append(f'if (!{name}{allowed}) return vm.throwTypeError("argument {index + 1} is not of type {t.name}");')
        return name

    def begin(self, m, i, symbol):
        lines = [f"Value {symbol}(VM& vm, Args& args) {{"]
        # Nodes and windows may be of another document than the function.
        own = "Context::of(*self)" if self.is_node(i.name) else "static_cast<WindowTarget*>(self)->context" if "Global" in i.ext else None
        if m.static or m.kind == "constructor":
            return lines + ["  Context& c = Context::of(vm);", "  static_cast<void>(args);"]
        lines.append(f"  Context& {'realm' if own else 'c'} = Context::of(vm);")
        lines.append(f"  auto* const self = static_cast<{self.cpp(i.name)}*>(nativeThis({'realm' if own else 'c'}, args, Id::{i.name}));")
        lines.append(f"  if (!self) return illegal(vm, {quoted(i.name)}, {quoted(m.name)});")
        if own:
            lines.append(f"  Context& c = {own};")
        return lines

    def finish(self, lines, call, result):
        if result == "void":
            lines.append(f"  {call};")
            lines.append("  return done(c);")
        else:
            lines.append(f"  TRY(const auto result, {call});")
            lines.append("  return done(c, toJs(c, result));")
        lines.append("}")
        self.code += lines

    def operation(self, m, i):
        symbol = f"{'static' if m.static else 'call'}_{i.name}_{m.name}"
        impl = f"{m.owner}_{m.name}"
        outer = symbol
        if m.type.name == "Promise":
            symbol += "_"
        lines = self.begin(m, i, symbol)
        required = 0
        for a in m.args:
            if a.optional or a.variadic:
                break
            required += 1
        if required:
            lines.append(f'  if (args.count < {required}) return tooFew(vm, {quoted(m.name)}, {required});')
        self.sink = f"{m.owner} {m.name}"
        values, parameters, conversions = [], [], []
        for index, a in enumerate(m.args):
            if a.variadic:
                values.append(f"rest(args, {index})")
                parameters.append(f"std::span<const js::Value> {a.name}")
                continue
            values.append(self.convert(a, index, conversions))
            has_default = a.default is not None and a.default != "null" and a.type.name in PLAIN
            parameters.append(f"{self.parameter_type(a.type, a.optional and not has_default)} {a.name}")
        lines += ["  " + line for line in conversions]
        result = self.return_type(m.type)
        self.declare(m, i, impl, result, parameters)
        own = [] if m.static else ["*self"]
        self.finish(lines, f"{impl}({', '.join(['c'] + own + values)})", result)
        self.promise(m, outer)
        return outer, required

    def promise(self, m, symbol):
        """What returns a promise throws nothing, whatever is wrong."""
        if m.type.name == "Promise":
            self.code += [f"Value {symbol}(VM& vm, Args& args) {{", f"  const Value result = {symbol}_(vm, args);",
                          "  return vm.hasException() ? rejected(vm) : result;", "}"]

    def constructor(self, m, i):
        symbol = f"new_{i.name}"
        lines = [f"Value {symbol}(VM& vm, Args& args) {{", "  Context& c = Context::of(vm);"]
        lines.append(f"  if (!args.isConstruct()) return needsNew(vm, {quoted(i.name)});")
        required = sum(1 for a in m.args if not a.optional and not a.variadic)
        if required:
            lines.append(f'  if (args.count < {required}) return tooFew(vm, {quoted(i.name)}, {required});')
        self.sink = f"{i.name} constructor"
        values, parameters = [], []
        for index, a in enumerate(m.args):
            if a.variadic:
                values.append(f"rest(args, {index})")
                parameters.append(f"std::span<const js::Value> {a.name}")
                continue
            conversions = []
            values.append(self.convert(a, index, conversions))
            lines += ["  " + line for line in conversions]
            has_default = a.default is not None and a.default != "null" and a.type.name in PLAIN
            parameters.append(f"{self.parameter_type(a.type, a.optional and not has_default)} {a.name}")
        if "Fields" in i.ext:
            lines.append(f"  TRY(const auto result, Event_make(c, Id::{i.name}, {', '.join(values)}));")
            lines += ["  return constructed(c, args, toJs(c, result));", "}"]
            self.code += lines
            return symbol, required
        self.header.append(f"{self.cpp(i.name)}* {i.name}_new({', '.join(['Context& c'] + parameters)});")
        lines.append(f"  TRY(const auto result, {i.name}_new({', '.join(['c'] + values)}));")
        lines.append("  return constructed(c, args, toJs(c, result));")
        lines.append("}")
        self.code += lines
        return symbol, required

    def reflection(self, m):
        """Name of the content attribute, or None."""
        r = m.ext.get("Reflect") or m.ext.get("ReflectUrl")
        if not r:
            return None
        return m.name.lower() if r is True else r

    def attribute(self, m, i):
        impl = f"{m.owner}_{m.name}"
        getter = f"get_{i.name}_{m.name}"
        setter = None
        t = m.type
        if t.name == "EventHandler":
            return None, None
        lines = self.begin(m, i, getter + "_" if t.name == "Promise" else getter)
        result = self.return_type(t)
        content = self.reflection(m)
        own = "" if m.static else ", *self"
        if content:
            q = quoted(content)
            if "ReflectUrl" in m.ext:
                call = f"reflectUrl(c, *self, {q})"
            elif "Values" in m.ext:
                missing = m.ext.get("Missing", "")
                call = f"reflectOneOf(*self, {q}, {quoted(m.ext['Values'])}, {quoted(missing)}, {quoted(m.ext.get('Invalid', missing))})"
            elif t.name == "boolean":
                call = f"self->hasAttribute({q})"
            elif t.name in ("long", "unsigned long"):
                call = f"reflectNumber(*self, {q}, {m.ext.get('Default', '0')}, {str(t.name == 'long').lower()})"
                if t.name == "unsigned long":
                    call = f"static_cast<uint32_t>({call})"
            else:
                call = f"textOrNull(self->attribute({q}))" if t.nullable else f"self->attributeOrEmpty({q})"
        elif "Svg" in m.ext:
            kind = t.name.removeprefix("SVGAnimated")
            name = m.name if m.ext["Svg"] is True else m.ext["Svg"]
            axis = f"'{m.ext['Axis']}'" if "Axis" in m.ext else "0"
            fields = [quoted("svg:" + m.name), quoted(name), quoted(m.ext.get("Default", "")), quoted(m.ext.get("Values", ""))]
            lines.append(f"  static constexpr SvgSpec kSpec{{SvgSpec::Kind::{kind}, Id::{t.name}, {', '.join(fields)}, {axis}, {m.ext.get('Part', 0)}}};")
            call = "svgAnimated(c, *self, kSpec)"
        elif t.name == "any" and "Fields" in i.ext:
            call = f"field(c{own}, {quoted(m.name)})"
        else:
            # What is inherited has the getter of the interface above.
            source = f"{i.parent}_{m.name}" if m.inherit else impl
            self.declare(m, i, source, result, [])
            call = f"{source}(c{own})"
        self.finish(lines, call, result)
        self.promise(m, getter)
        if m.readonly and "PutForwards" not in m.ext and "Replaceable" not in m.ext:
            return getter, None
        setter = f"set_{i.name}_{m.name}"
        lines = self.begin(m, i, setter)
        if "PutForwards" in m.ext:
            lines.append(f"  TRY(const Value target, toJs(c, {impl}(c{own})));")
            lines.append(f"  if (target.isObject()) target.asObject()->put(vm, vm.key({quoted(m.ext['PutForwards'])}), args[0]);")
            lines += ["  return done(c);", "}"]
            self.code += lines
            return getter, setter
        if "Replaceable" in m.ext:
            lines.append(f"  static_cast<void>(self);")
            lines.append(f"  replaceProperty(c, args, {quoted(m.name)});")
            lines += ["  return done(c);", "}"]
            self.code += lines
            return getter, setter
        conversions = []
        if t.name in self.all:
            conversions = [f"auto* const a0 = static_cast<{self.cpp(t.name)}*>(native(c, args[0], Id::{t.name}));",
                           f'if (!a0{" && !args[0].isNullish()" if t.nullable else ""}) return vm.throwTypeError("the value is not of type {t.name}");']
            value = "a0"
        else:
            self.sink = f"{m.owner} {m.name}"
            if "Trusted" in m.ext:
                t = Type(t.name)  # null was taken care of
            value = self.convert(Argument(m.type, "value", ext=m.ext), 0, conversions)
        lines += ["  " + line for line in conversions]
        if content:
            q = quoted(content)
            if t.name == "boolean":
                lines.append(f"  if (a0) self->setAttribute(Atom({q}), \"\");")
                lines.append(f"  else self->removeAttribute({q});")
            elif PLAIN[t.name] == "std::string" and t.nullable:
                lines.append(f"  if (a0) self->setAttribute(Atom({q}), *a0);")
                lines.append(f"  else self->removeAttribute({q});")
            elif PLAIN[t.name] == "std::string":
                lines.append(f"  self->setAttribute(Atom({q}), a0);")
            else:
                lines.append(f"  self->setAttribute(Atom({q}), std::to_string(a0));")
            lines += ["  return done(c);", "}"]
            self.code += lines
        else:
            name = f"{m.owner}_set_{m.name}"
            self.declare(m, i, name, "void", [f"{self.parameter_type(t)} value"])
            self.finish(lines, f"{name}(c{own}, {value})", "void")
        return getter, setter

    def is_html(self, i):
        while i and i.name != "HTMLElement":
            i = self.all.get(i.parent)
        return i is not None

    def number(self, order):
        """Numbers the interfaces so that those derived from one follow it."""
        count = [1]

        def visit(i):
            i.id = count[0]
            count[0] += 1
            for child in i.children:
                visit(child)
            i.last = count[0] - 1

        for i in order:
            if i.parent:
                if i.parent not in self.all:
                    sys.exit(f"{i.name}: unknown parent {i.parent}")
                self.all[i.parent].children.append(i)
        for i in order:
            if not i.parent:
                visit(i)
        return sorted(order, key=lambda i: i.id)

    def run(self, includes):
        self.declared = set()
        for name, mixin in includes:
            self.all[name].members += self.all[mixin].members
        order = self.number([i for i in self.all.values() if not i.mixin])
        forward = sorted({self.cpp(i.name) for i in order if not self.is_node(i.name)} |
                         {i.ext["Cpp"] for i in self.all.values() if i.mixin and not i.ext.get("Cpp", "dom::").startswith("dom::")})
        tables = []
        for i in order:
            rows, constants, construct = [], [], ("nullptr", 0)
            for m in i.members:
                flags = []
                if m.static:
                    flags.append("kStatic")
                if "Unforgeable" in m.ext:
                    flags.append("kUnforgeable")
                if m.ext.get("Exposed") == "Window":
                    flags.append("kNotInWorker")
                if m.ext.get("Exposed") == "ServiceWorker":
                    flags.append("kOnlyWithServiceWorkers")
                if m.ext.get("Exposed") == "Caches":
                    flags.append("kOnlyWithCaches")
                shown = " | ".join(flags) or "0"
                if m.kind == "constructor":
                    construct = self.constructor(m, i)
                elif m.kind == "const":
                    constants.append(f"{{{quoted(m.name)}, {m.value}}}")
                elif m.kind == "iterable":
                    if m.value == "pairs":
                        self.header.append(f"void {i.name}_pairs(Context& c, {self.cpp(i.name)}& self, js::ValueList& keys, js::ValueList& values);")
                        self.code += [f"void pairs_{i.name}(Context& c, void* self, js::ValueList& keys, js::ValueList& values) {{",
                                      f"  {i.name}_pairs(c, *static_cast<{self.cpp(i.name)}*>(self), keys, values);", "}"]
                        rows.append(f"{{Member::Pairs, \"\", nullptr, nullptr, 0, {'kSetlike' if 'Setlike' in m.ext else 0}, pairs_{i.name}}}")
                    else:
                        rows.append("{Member::Items, \"\", nullptr, nullptr, 0, %s, nullptr}" % ("kOnlyIterator" if "OnlyIterator" in m.ext else "0"))
                elif m.kind == "attribute":
                    if m.type.name == "EventHandler":
                        rows.append(f"{{Member::Handler, {quoted(m.name)}, nullptr, nullptr, 0, {shown}, nullptr}}")
                        continue
                    getter, setter = self.attribute(m, i)
                    rows.append(f"{{Member::Attribute, {quoted(m.name)}, {getter}, {setter or 'nullptr'}, 0, {shown}, nullptr}}")
                    if getattr(m, "stringifier", False):
                        rows.append(f"{{Member::Operation, \"toString\", {getter}, nullptr, 0, 0, nullptr}}")
                else:
                    symbol, required = self.operation(m, i)
                    rows.append(f"{{Member::Operation, {quoted(m.name)}, {symbol}, nullptr, {required}, {shown}, nullptr}}")
            if construct[0] == "nullptr" and self.is_html(i):
                construct = (f"elementConstructor<Id::{i.name}>", 0)
            table, consts = "nullptr", "nullptr"
            if rows:
                table = f"members_{i.name}"
                tables.append(f"constexpr Member {table}[] = {{\n  " + ",\n  ".join(rows) + "};")
            if constants:
                consts = f"constants_{i.name}"
                tables.append(f"constexpr Constant {consts}[] = {{" + ", ".join(constants) + "};")
            parent = self.all[i.parent].id if i.parent else 0
            flags = [f for e, f in (("Global", "kGlobal"), ("NoObject", "kNoObject"), ("Namespace", "kNamespace")) if e in i.ext]
            flags += {"Worker": ["kInWorker"], "DedicatedWorker": ["kInWorker", "kNotInServiceWorker"], "OnlyWorker": ["kOnlyInWorker"],
                      "ServiceWorker": ["kWithServiceWorkers"],
                      "OnlyServiceWorker": ["kOnlyInWorker", "kOnlyInServiceWorker"],
                      "ServiceWorkerInWorker": ["kWithServiceWorkers", "kInWorker"],
                      "Caches": ["kWithCaches", "kInWorker"]}.get(i.ext.get("Exposed"), [])
            i.row = (f"{{{quoted(i.name)}, {i.id}, {i.last}, {parent}, {table}, {len(rows)}, {consts}, {len(constants)}, "
                     f"{construct[0]}, {construct[1]}, {' | '.join(flags) or '0'}}}")
        header = ["// Generated from the IDL files by generate.py.", "#pragma once", "",
                  '#include <optional>', '#include <span>', '#include <string>', '', '#include "dom/dom.h"',
                  '#include "js/object.h"', "", "namespace twb::bindings {", "",
                  "class Context;", "class BodyObject;"] + [f"class {f};" for f in forward] + [
                  "", "enum class Id : uint16_t {", "  None,"] + [f"  {i.name}," for i in order] + ["  kCount", "};", ""]
        header += self.header + ["", "}  // namespace twb::bindings", ""]
        code = ["// Generated from the IDL files by generate.py.", '#include "bindings/canvas.h"', '#include "bindings/custom_elements.h"', '#include "bindings/glue.h"', '#include "bindings/messages.h"', '#include "bindings/observers.h"', '#include "bindings/range.h"', '#include "bindings/streams.h"', '#include "bindings/svg.h"', '#include "bindings/transfer.h"', '#include "bindings/web_socket.h"', '#include "bindings/worker.h"', '#include "bindings/service_worker.h"', '#include "bindings/service_worker_clients.h"', "",
                "namespace twb::bindings {", "namespace {", ""] + self.code + [""] + tables + ["", "}  // namespace", "",
                "const Interface kInterfaces[] = {", '  {"", 0, 0, 0, nullptr, 0, nullptr, 0, nullptr, 0, kNoObject},',
                "  " + ",\n  ".join(i.row for i in order) + "};", f"const size_t kInterfaceCount = {len(order) + 1};",
                "", "}  // namespace twb::bindings", ""]
        return "\n".join(header), "\n".join(code)


def main():
    out = Path(sys.argv[1])
    interfaces, includes = {}, []
    for path in sys.argv[2:]:
        Parser(Path(path).read_text(), path).file(interfaces, includes)
    header, code = Generator(interfaces).run(includes)
    out.mkdir(parents=True, exist_ok=True)
    (out / "interfaces.h").write_text(header)
    (out / "interfaces.cc").write_text(code)


main()
