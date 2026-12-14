"""Fail when a native registration under compat/ names a Gesher class or method that is gone.

The natives Gesher registers for its own Java classes are tolerant by design:
RegisterGesherNatives returns 0 when FindClass fails, the gRegJNI loop and the
builtin libraries' JNI_OnLoad skip a class that is not on the class path, and a
RegisterNatives failure is logged and cleared. A renamed class, a misspelled
method or a changed Java signature therefore drops natives with no build or test
failure; the first sign is an UnsatisfiedLinkError, or a feature that quietly
reports itself unavailable, on a user's machine.

This check reads the sources only. It collects every JNINativeMethod table
under compat/ and links it to the class name it is registered for (a string
literal next to the table in a call or a row, or a variable holding a literal or
a FindClass result). For each com/gesher/... class it then requires that
app/java declares the class and, for every row, a `native` method of that name
whose descriptor, derived from the Java parameter and return types, equals the
row's. Every other com/gesher/... class literal in compat/ (gRegJNI rows,
FindClass for callbacks) must name a class that exists. Framework and libcore
classes are not in app/java and are only listed as out of scope.

It also fails when a compat/ source declares RegisterGesherNatives itself: the
declaration lives in compat/framework/include/gesher_jni.h, so a signature change
cannot leave a stale copy behind (RFC #713).

Usage: python3 tools/check_jni_registrations.py [--root REPO] [--verbose]
"""
import argparse
from dataclasses import dataclass, field
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
NATIVE_SOURCES = Path("compat")
JAVA_SOURCES = Path("app/java")
NATIVE_SUFFIXES = {".cc", ".cpp", ".c", ".h", ".inc"}
CHECKED_PREFIX = "com/gesher/"
# RegisterGesherNatives is declared in this header and defined in this source; every
# other compat/ file includes the header instead of declaring it again (RFC #713).
REGISTER_HEADER = Path("compat/framework/include/gesher_jni.h")
REGISTER_DEFINITION = Path("compat/framework/services_natives.cc")

PRIMITIVES = {"boolean": "Z", "byte": "B", "char": "C", "short": "S", "int": "I",
              "long": "J", "float": "F", "double": "D", "void": "V"}
JAVA_LANG = {"Boolean", "Byte", "CharSequence", "Character", "Class", "ClassLoader",
             "Double", "Enum", "Error", "Exception", "Float", "Integer", "Iterable", "Long",
             "Number", "Object", "Runnable", "RuntimeException", "Short", "String",
             "StringBuilder", "Thread", "Throwable", "Void"}

CPP_COMMENT = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'')
TABLE = re.compile(r'\bJNINativeMethod\s+(\w+)\s*\[\s*\w*\s*\]\s*=\s*\{')
STRING = r'"(?:\\.|[^"\\\n])*"'
ROW = re.compile(r'\{\s*(' + STRING + r')\s*,\s*([^,{}]*),')
REGISTER_DECLARATION = re.compile(r'\bint\s+RegisterGesherNatives\s*\(')
STRING_MACRO = re.compile(r'^[ \t]*#[ \t]*define[ \t]+(\w+)[ \t]+((?:' + STRING + r'[ \t]*)+)$',
                          re.M)
DESCRIPTOR_TOKEN = re.compile(STRING + r'|\w+|\S')
CLASS_LITERAL = re.compile(r'"((?:[a-z_][\w]*/)+[A-Za-z_$][\w$]*)"')
LITERAL_BEFORE_TABLE = re.compile(r'"((?:[a-z_]\w*/)+[A-Za-z_$][\w$]*)"\s*,\s*&?\s*(\w+)\b')
NAME_BEFORE_TABLE = re.compile(r'[(,{]\s*(?=(\w+)\s*,\s*&?\s*(\w+)\s*[,)\[])')
STRING_BINDING = re.compile(r'\b(\w+)\s*(?:\[\s*\])?\s*=\s*"((?:[a-z_]\w*/)+[A-Za-z_$][\w$]*)"')
EXPORTED_NATIVE = re.compile(r'\bJava_(com_gesher_\w+)\s*\(([^()]*)\)\s*\{')
FIND_CLASS_BINDING = re.compile(
    r'\b(\w+)\s*=\s*(?:\w+\s*->\s*|\(\s*\*\s*\w+\s*\)\s*->\s*)?(?:FindClass|FindClassOrDie)'
    r'\s*\(\s*(?:\w+\s*,\s*)?"((?:[a-z_]\w*/)+[A-Za-z_$][\w$]*)"\s*\)')

JAVA_TRIVIA = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'')
JAVA_TYPE_DECLARATION = re.compile(
    r'\b(?:class|interface|enum|record|@interface)\s+([A-Za-z_$][\w$]*)[^;{]*\{')
JAVA_NATIVE_METHOD = re.compile(
    r'(?<![\w$])native\s+((?:[\w$.]+(?:\s*<[^;{}()]*>)?(?:\s*\[\s*\])*)(?:\s+|(?<=\]))'
    r')([A-Za-z_$][\w$]*)\s*\(([^)]*)\)')


@dataclass(frozen=True)
class Location:
    path: Path
    line: int

    def __str__(self):
        return f"{self.path.as_posix()}:{self.line}"


@dataclass(frozen=True)
class Row:
    name: str
    descriptor: str | None      # None when the source expression cannot be read
    where: Location


@dataclass
class Table:
    name: str
    offset: int
    where: Location
    rows: list = field(default_factory=list)


@dataclass(frozen=True)
class Registration:
    """A table registered for a JNI class name (slash-separated binary name)."""
    class_name: str
    table: Table
    where: Location


@dataclass(frozen=True)
class ExportedNative:
    """A JNI function found by its Java_<class>_<method> symbol name, not registered."""
    class_name: str
    method: str
    java_parameters: int
    where: Location


@dataclass(frozen=True)
class ClassReference:
    class_name: str
    where: Location


@dataclass(frozen=True)
class NativeMethod:
    name: str
    descriptor: str
    where: Location


def blank(pattern, text, keep_strings):
    """Blanks comments (and literals unless kept), preserving offsets and lines."""
    def replace(match):
        if keep_strings and match[0][0] in "\"'":
            return match[0]
        return "".join("\n" if c == "\n" else " " for c in match[0])
    return pattern.sub(replace, text)


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def c_string(literals):
    """The value of adjacent C string literals with only simple escapes."""
    return "".join(re.findall(r'"((?:\\.|[^"\\])*)"', literals)).replace('\\"', '"')


def matching_brace(text, open_offset):
    depth = 0
    for i in range(open_offset, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i
    return len(text)


# --- compat/: tables, registrations and class references ------------------------------

def string_expression(expression, macros):
    """The value of adjacent string literals and string macros, or None for anything else."""
    value = []
    for token in DESCRIPTOR_TOKEN.findall(expression):
        if token.startswith('"'):
            value.append(c_string(token))
        elif token in macros:
            value.append(macros[token])
        else:
            return None
    return "".join(value) if value else None


def native_tables(code, path):
    macros = {match[1]: c_string(match[2]) for match in STRING_MACRO.finditer(code)}
    tables = []
    for match in TABLE.finditer(code):
        open_brace = match.end() - 1
        body = code[open_brace:matching_brace(code, open_brace) + 1]
        table = Table(match[1], match.start(), Location(path, line_of(code, match.start())))
        for row in ROW.finditer(body):
            offset = open_brace + row.start()
            table.rows.append(Row(c_string(row[1]), string_expression(row[2], macros),
                                  Location(path, line_of(code, offset))))
        tables.append(table)
    return tables


def nearest_before(candidates, offset):
    """The candidate (offset, value) defined last before offset, else the first one."""
    before = [c for c in candidates if c[0] <= offset]
    return (before[-1] if before else candidates[0])[1]


def registrations_in(code, path):
    """Each table of this file linked to the class names it is registered for."""
    tables = native_tables(code, path)
    by_name = {}
    for table in tables:
        by_name.setdefault(table.name, []).append((table.offset, table))
    bindings = {}
    for pattern in (STRING_BINDING, FIND_CLASS_BINDING):
        for match in pattern.finditer(code):
            bindings.setdefault(match[1], []).append((match.start(), match[2]))
    found = set()
    for match in LITERAL_BEFORE_TABLE.finditer(code):
        if match[2] in by_name:
            found.add((match[1], match[2], match.start()))
    for match in NAME_BEFORE_TABLE.finditer(code):
        if match[2] in by_name and match[1] in bindings:
            found.add((nearest_before(bindings[match[1]], match.start()), match[2],
                       match.start()))
    registrations = [
        Registration(class_name, nearest_before(by_name[table], offset),
                     Location(path, line_of(code, offset)))
        for class_name, table, offset in sorted(found, key=lambda f: f[2])]
    linked = {id(r.table) for r in registrations}
    unlinked = [table for table in tables if id(table) not in linked and table.rows]
    return registrations, unlinked


def unmangle(part):
    """One component of a JNI short name: _1 is '_', _0xxxx a UTF-16 code unit."""
    part = re.sub(r"_0([0-9a-f]{4})", lambda m: chr(int(m[1], 16)), part)
    return part.replace("_1", "_")


def exported_natives_in(code, path):
    exported = []
    for match in EXPORTED_NATIVE.finditer(code):
        if "__" in match[1]:          # overloaded long name: not used by Gesher
            continue
        parts = [unmangle(p) for p in re.split(r"_(?![0-9])", match[1])]
        c_parameters = [p for p in match[2].split(",") if p.strip() and p.strip() != "void"]
        exported.append(ExportedNative("/".join(parts[:-1]), parts[-1],
                                       len(c_parameters) - 2,
                                       Location(path, line_of(code, match.start()))))
    return exported


def class_references_in(code, path):
    return [ClassReference(match[1], Location(path, line_of(code, match.start())))
            for match in CLASS_LITERAL.finditer(code)
            if match[1].startswith(CHECKED_PREFIX)]


def scan_natives(root):
    registrations, unlinked, references, exported = [], [], [], []
    for path in sorted((root / NATIVE_SOURCES).rglob("*")):
        if path.suffix not in NATIVE_SUFFIXES or not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        if not any(marker in text for marker in ("JNINativeMethod", CHECKED_PREFIX,
                                                 "Java_com_gesher_")):
            continue
        code = blank(CPP_COMMENT, text, keep_strings=True)
        relative = path.relative_to(root)
        found, loose = registrations_in(code, relative)
        registrations.extend(found)
        unlinked.extend(loose)
        references.extend(class_references_in(code, relative))
        exported.extend(exported_natives_in(code, relative))
    return registrations, unlinked, references, exported


def own_register_declarations(root):
    """Problems for compat/ sources that declare or define RegisterGesherNatives themselves."""
    problems = []
    for path in sorted((root / NATIVE_SOURCES).rglob("*")):
        relative = path.relative_to(root)
        if (path.suffix not in NATIVE_SUFFIXES or not path.is_file()
                or relative in (REGISTER_HEADER, REGISTER_DEFINITION)):
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        if "RegisterGesherNatives" not in text:
            continue
        code = blank(CPP_COMMENT, text, keep_strings=False)
        problems += [f"{relative.as_posix()}:{line_of(code, match.start())}: declares "
                     f"RegisterGesherNatives itself; include {REGISTER_HEADER.name} "
                     f"({REGISTER_HEADER.as_posix()})"
                     for match in REGISTER_DECLARATION.finditer(code)]
    return problems


# --- app/java: classes and their native methods ---------------------------------------

class JavaSources:
    """Native method declarations of app/java classes, by JNI class name."""

    def __init__(self, root):
        self.root = root
        self._files = {}

    def has_type(self, class_name):
        return self._parsed(class_name.split("$")[0]).get(class_name) is not None

    def natives(self, class_name):
        """The class's native methods, or None when app/java does not declare the class."""
        return self._parsed(class_name.split("$")[0]).get(class_name)

    def _parsed(self, top_level):
        if top_level not in self._files:
            self._files[top_level] = self._parse(top_level)
        return self._files[top_level]

    def _parse(self, top_level):
        path = self.root / JAVA_SOURCES / (top_level + ".java")
        if not path.is_file():
            return {}
        text = path.read_text(encoding="utf-8", errors="replace")
        code = blank(JAVA_TRIVIA, text, keep_strings=False)
        package = top_level.rsplit("/", 1)[0] if "/" in top_level else ""
        declared = self._declared_types(code, package)
        imports = {name.rsplit(".", 1)[-1]: name.replace(".", "/")
                   for name in re.findall(r'\bimport\s+(?!static\b)([\w.]+)\s*;', code)}
        context = TypeContext(self.root, package, imports, declared)
        result = {}
        for class_name, (body_start, body_end) in declared.items():
            nested = [span for name, span in declared.items()
                      if name != class_name and span[0] > body_start and span[1] < body_end]
            methods = []
            for match in JAVA_NATIVE_METHOD.finditer(code, body_start, body_end):
                if any(start <= match.start() <= end for start, end in nested):
                    continue
                descriptor = context.descriptor(match[3], match[1])
                methods.append(NativeMethod(match[2], descriptor,
                                            Location(path.relative_to(self.root),
                                                     line_of(code, match.start()))))
            result[class_name] = methods
        return result

    @staticmethod
    def _declared_types(code, package):
        """JNI name -> (body start, body end) of every type the file declares."""
        spans = []
        for match in JAVA_TYPE_DECLARATION.finditer(code):
            open_brace = match.end() - 1
            spans.append((match[1], open_brace, matching_brace(code, open_brace)))
        prefix = package + "/" if package else ""
        declared = {}
        for name, start, end in spans:
            enclosing = [n for n, s, e in spans if s < start and end < e]
            declared[prefix + "$".join(enclosing + [name])] = (start, end)
        return declared


@dataclass
class TypeContext:
    root: Path
    package: str
    imports: dict
    declared: dict

    def descriptor(self, parameters, return_type):
        params = [p for p in split_parameters(parameters) if p]
        return "(" + "".join(self.type_descriptor(parameter_type(p)) for p in params) + ")" + \
            self.type_descriptor(return_type)

    def type_descriptor(self, java_type):
        java_type = re.sub(r"<.*>", "", java_type).replace(" ", "")
        dimensions = java_type.count("[]") + java_type.count("...")
        base = java_type.replace("[]", "").replace("...", "")
        if base in PRIMITIVES:
            element = PRIMITIVES[base]
        else:
            element = "L" + self.binary_name(base) + ";"
        return "[" * dimensions + element

    def binary_name(self, name):
        first, _, rest = name.partition(".")
        nested = "$" + rest.replace(".", "$") if rest else ""
        if first[:1].islower():                       # fully qualified
            parts = name.split(".")
            split = next((i for i, part in enumerate(parts) if part[:1].isupper()), len(parts))
            return "/".join(parts[:split + 1]) + "".join("$" + p for p in parts[split + 1:])
        if first in self.imports:
            return self.imports[first] + nested
        for declared in self.declared:
            if declared.rsplit("$", 1)[-1] == first or declared.rsplit("/", 1)[-1] == first:
                return declared + nested
        if (self.root / JAVA_SOURCES / self.package / (first + ".java")).is_file():
            return f"{self.package}/{first}{nested}"
        if first in JAVA_LANG:
            return "java/lang/" + first + nested
        return "?/" + first + nested                  # unresolved: compared by simple name


def split_parameters(parameters):
    depth, current, parts = 0, [], []
    for c in parameters:
        if c == "<":
            depth += 1
        elif c == ">":
            depth -= 1
        if c == "," and depth == 0:
            parts.append("".join(current).strip())
            current = []
        else:
            current.append(c)
    parts.append("".join(current).strip())
    return parts


def parameter_type(parameter):
    """The type of one parameter declaration, without annotations, modifiers or name."""
    parameter = re.sub(r"@[\w.]+(?:\([^)]*\))?", " ", parameter)
    parameter = re.sub(r"\bfinal\b", " ", parameter).strip()
    parameter = re.sub(r"\s*\[\s*\]", "[]", parameter)
    match = re.fullmatch(r"(.+?)\s*(\.\.\.)?\s*\b[A-Za-z_$][\w$]*((?:\[\])*)", parameter,
                         re.S)
    if not match:
        return parameter
    return match[1].strip() + (match[2] or "") + match[3]


def parameter_count(descriptor):
    parameters = descriptor[1:descriptor.index(")")]
    return len(re.findall(r"\[*(?:L[^;]+;|[ZBCSIJFD])", parameters))


DESCRIPTOR_TYPE = re.compile(r"\[*(?:L[^;]+;|[ZBCSIJFDV])")


def descriptor_types(descriptor):
    """Parameter types and the return type of a method descriptor, in order."""
    parameters, _, result = descriptor[1:].partition(")")
    return DESCRIPTOR_TYPE.findall(parameters) + [result]


def simple_name(type_descriptor):
    return re.split(r"[/$]", type_descriptor.rstrip(";"))[-1]


def same_type(java_type, jni_type):
    """Equal types; a Java class the source did not resolve ("?/") matches by simple name."""
    if "L?/" not in java_type:
        return java_type == jni_type
    dimensions = java_type[:java_type.index("L")]
    return (jni_type.startswith(dimensions + "L")
            and simple_name(jni_type) == simple_name(java_type))


def descriptors_match(java, jni):
    java_types, jni_types = descriptor_types(java), descriptor_types(jni)
    return len(java_types) == len(jni_types) and all(map(same_type, java_types, jni_types))


def parameter_count(descriptor):
    return len(descriptor_types(descriptor)) - 1


# --- the check ------------------------------------------------------------------------

def exported_problems(exported, java):
    for native in exported:
        natives = java.natives(native.class_name)
        if natives is None:
            yield (f"{native.where}: exports a native for {native.class_name}, which "
                   "app/java does not declare")
            continue
        named = [m for m in natives if m.name == native.method]
        if not any(parameter_count(m.descriptor) == native.java_parameters for m in named):
            declared = ", ".join(f"{m.descriptor} ({m.where})" for m in named) or "none"
            yield (f"{native.where}: exports {native.class_name}.{native.method} with "
                   f"{native.java_parameters} Java parameters; Java natives: {declared}")


def row_problem(class_name, row, natives):
    if row.descriptor is None:
        return (f"{row.where}: cannot read the descriptor of {class_name}.{row.name}; "
                "write it as string literals or a #define of string literals")
    named = [m for m in natives if m.name == row.name]
    if any(descriptors_match(m.descriptor, row.descriptor) for m in named):
        return None
    if not named:
        return (f"{row.where}: {class_name} declares no native method {row.name} "
                f"(registered as {row.descriptor})")
    declared = ", ".join(f"{m.descriptor} ({m.where})" for m in named)
    return (f"{row.where}: {class_name}.{row.name}{row.descriptor} does not match the "
            f"Java native {row.name}: {declared}")


def registration_problems(registrations, java):
    for registration in registrations:
        class_name = registration.class_name
        if not class_name.startswith(CHECKED_PREFIX):
            continue
        natives = java.natives(class_name)
        if natives is None:
            yield (f"{registration.where}: registers table {registration.table.name} for "
                   f"{class_name}, which app/java does not declare")
            continue
        for row in registration.table.rows:
            problem = row_problem(class_name, row, natives)
            if problem:
                yield problem


def reference_problems(references, registered, java):
    for reference in references:
        if reference.class_name not in registered and not java.has_type(reference.class_name):
            yield (f"{reference.where}: names {reference.class_name}, which app/java does "
                   "not declare")


def report(root, verbose=False):
    """Summary lines and problems; the check passes when there are no problems."""
    registrations, unlinked, references, exported = scan_natives(root)
    java = JavaSources(root)
    checked = sorted({r.class_name for r in registrations
                      if r.class_name.startswith(CHECKED_PREFIX)})
    problems = list(dict.fromkeys([*registration_problems(registrations, java),
                                   *reference_problems(references, checked, java),
                                   *exported_problems(exported, java),
                                   *own_register_declarations(root)]))
    out_of_scope = sorted({r.class_name for r in registrations} - set(checked))
    rows = sum(len(r.table.rows) for r in registrations if r.class_name in checked)
    lines = [f"checked: {len(checked)} com/gesher classes, {rows} registered methods, "
             f"{len({r.class_name for r in references})} com/gesher class names, "
             f"{len(exported)} exported Java_com_gesher_ functions"]
    if verbose:
        lines += [f"  {name}" for name in checked]
    lines.append(f"out of scope (framework/libcore, not in app/java): {len(out_of_scope)} "
                 "classes" + (": " + " ".join(out_of_scope) if verbose else ""))
    lines += [f"unlinked table (class not resolved from source): {table.name} at "
              f"{table.where}" for table in unlinked]
    return lines, problems


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args(argv)
    lines, problems = report(args.root.resolve(), args.verbose)
    for line in lines:
        print(line)
    for problem in problems:
        print("FAIL " + problem, file=sys.stderr)
    print(f"{len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
