#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check relative links in changed Markdown files."""

import html
import os
import posixpath
import re
import subprocess
import sys
import unicodedata
from pathlib import Path
from urllib.parse import unquote, urlsplit


def masked(text, inline=True):
    """Blank code and comments while keeping line numbers stable."""
    lines = []
    fence = None
    for line in text.splitlines(keepends=True):
        match = re.match(r" {0,3}(`{3,}|~{3,})", line)
        if fence:
            if match and match.group(1)[0] == fence[0] and len(match.group(1)) >= fence[1]:
                fence = None
            lines.append("".join("\n" if char == "\n" else " " for char in line))
        elif match:
            fence = (match.group(1)[0], len(match.group(1)))
            lines.append("".join("\n" if char == "\n" else " " for char in line))
        else:
            lines.append(line)
    text = "".join(lines)

    def blank(match):
        return "".join("\n" if char == "\n" else " " for char in match.group(0))

    text = re.sub(r"<!--.*?-->", blank, text, flags=re.DOTALL)
    text = re.sub(r"<(pre|code)\b[^>]*>.*?</\1\s*>", blank, text, flags=re.DOTALL | re.IGNORECASE)

    if not inline:
        return text

    # Match inline code spans by equal-length backtick runs.
    runs = list(re.finditer(r"`+", text))
    replacements = []
    index = 0
    while index < len(runs):
        opening = runs[index]
        length = len(opening.group(0))
        closing_index = next(
            (candidate for candidate in range(index + 1, len(runs))
             if len(runs[candidate].group(0)) == length),
            None,
        )
        if closing_index is None:
            index += 1
            continue
        closing = runs[closing_index]
        replacements.append((opening.start(), closing.end()))
        index = closing_index + 1

    for start, end in reversed(replacements):
        text = text[:start] + blank_text(text[start:end]) + text[end:]
    return text


def blank_text(text):
    return "".join("\n" if char == "\n" else " " for char in text)


def line_number(text, offset):
    return text.count("\n", 0, offset) + 1


def escaped(text, offset):
    backslashes = 0
    offset -= 1
    while offset >= 0 and text[offset] == "\\":
        backslashes += 1
        offset -= 1
    return backslashes % 2 == 1


def inline_links(text):
    """Yield (line, destination) from Markdown inline links and images."""
    for match in re.finditer(r"\]\(", text):
        close = match.start()
        if escaped(text, close) or escaped(text, close + 1):
            continue
        depth = 0
        opening = None
        for offset in range(close, -1, -1):
            if escaped(text, offset):
                continue
            if text[offset] == "]":
                depth += 1
            elif text[offset] == "[":
                depth -= 1
                if depth == 0:
                    opening = offset
                    break
        if opening is None:
            continue

        offset = match.end()
        while offset < len(text) and text[offset].isspace():
            offset += 1
        if offset == len(text):
            continue

        if text[offset] == "<":
            start = offset + 1
            offset = start
            while offset < len(text) and (text[offset] != ">" or escaped(text, offset)):
                offset += 1
            destination = text[start:offset]
        else:
            start = offset
            nesting = 0
            while offset < len(text):
                char = text[offset]
                if escaped(text, offset):
                    offset += 1
                elif char == "(":
                    nesting += 1
                elif char == ")":
                    if nesting == 0:
                        break
                    nesting -= 1
                elif char.isspace() and nesting == 0:
                    break
                offset += 1
            destination = text[start:offset]

        if destination:
            destination = re.sub(r"\\([\\`*_{}\[\]()#+.!|>~-])", r"\1", destination)
            yield line_number(text, opening), html.unescape(destination)

    # Reference-link definitions are links even when their labels are unused.
    for match in re.finditer(r"^ {0,3}\[[^\]\n]+\]:\s*(?:<([^>\n]*)>|(\S+))", text, re.MULTILINE):
        destination = match.group(1) if match.group(1) is not None else match.group(2)
        if destination:
            yield line_number(text, match.start()), html.unescape(destination)


def heading_anchors(text):
    anchors = set()
    counts = {}
    lines = text.splitlines()

    def add(title):
        title = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", title)
        title = re.sub(r"`+([^`]*)`+", r"\1", title)
        title = re.sub(r"<[^>]*>", "", title)
        title = html.unescape(title).strip().lower()
        slug = "".join(
            char if char.isalnum() or unicodedata.category(char).startswith("M") or char in "-_"
            else "-" if char.isspace() else ""
            for char in unicodedata.normalize("NFC", title)
        )
        slug = re.sub(r"-+", "-", slug).strip("-")
        if not slug:
            return
        count = counts.get(slug, 0)
        anchors.add(slug if count == 0 else f"{slug}-{count}")
        counts[slug] = count + 1

    previous = ""
    for line in lines:
        match = re.match(r"^ {0,3}#{1,6}(?:\s+|$)(.*)$", line)
        if match:
            add(re.sub(r"\s+#+\s*$", "", match.group(1)))
        elif re.match(r"^ {0,3}(?:=+|-+)\s*$", line) and previous.strip():
            add(previous.strip())
        previous = line

    for match in re.finditer(r"\b(?:id|name)\s*=\s*['\"]([^'\"]+)['\"]", text, re.IGNORECASE):
        anchors.add(html.unescape(match.group(1)))
    return anchors


def normalize_source(argument, root):
    path = Path(argument)
    if path.is_absolute():
        try:
            path = path.relative_to(root)
        except ValueError:
            return None
    normalized = Path(os.path.normpath(str(path)))
    if str(normalized) == "." or normalized.is_absolute() or ".." in normalized.parts:
        return None
    if normalized.suffix.lower() not in (".md", ".markdown"):
        return None
    return normalized.as_posix()


def resolve_link(source, destination):
    url = urlsplit(destination)
    if url.scheme or url.netloc or url.path.startswith("/"):
        return None
    path = unquote(url.path)
    fragment = unquote(url.fragment)
    if not path:
        return (source, fragment)
    target = posixpath.normpath(posixpath.join(posixpath.dirname(source), path))
    if target == ".." or target.startswith("../"):
        return (None, fragment)
    return (target, fragment)


def tracked_paths(paths):
    if not paths:
        return set()
    command = ["git", "ls-files", "--cached", "-z", "--"]
    command.extend(":(literal)" + path for path in sorted(paths))
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=False)
    except OSError:
        return set()
    if result.returncode != 0:
        return set()
    tracked = {os.fsdecode(path) for path in result.stdout.split(b"\0") if path}
    # A literal directory pathspec returns the files beneath that directory.
    return tracked | {str(parent) for path in tracked for parent in Path(path).parents}


def main(arguments):
    root = Path.cwd().resolve()
    sources = {}
    for argument in arguments:
        source = normalize_source(argument, root)
        if source is None or source in sources:
            continue
        path = root / source
        if not path.is_file():  # Deleted changed files need no content checks.
            continue
        try:
            sources[source] = path.read_text(encoding="utf-8")
        except (OSError, UnicodeError) as error:
            print(f"{source}: could not read Markdown: {error}", file=sys.stderr)
            return 1

    errors = []
    links = []
    for source, content in sources.items():
        for line, destination in inline_links(masked(content)):
            resolved = resolve_link(source, destination)
            if resolved is not None:
                target, fragment = resolved
                has_path = bool(urlsplit(destination).path)
                links.append((source, line, destination, target, fragment, has_path))

    missing = {target for _, _, _, target, _, _ in links if target and not (root / target).exists()}
    tracked = tracked_paths(missing)
    for source, line, destination, target, fragment, has_path in links:
        if target is None:
            errors.append(f"{source}:{line}: link leaves repository: {destination}")
            continue
        target_path = root / target
        if not target_path.exists() and target not in tracked:
            errors.append(f"{source}:{line}: missing link target: {destination}")
            continue
        # Fragment-only links are common in generated/badge documentation and
        # can rely on heading aliases this lightweight checker cannot infer.
        if has_path and fragment and target_path.is_file() and target_path.suffix.lower() in (".md", ".markdown"):
            target_content = sources.get(target)
            if target_content is None:
                try:
                    target_content = target_path.read_text(encoding="utf-8")
                except (OSError, UnicodeError):
                    continue
            anchors = heading_anchors(masked(target_content, inline=False))
            wanted = fragment[len("user-content-"):] if fragment.startswith("user-content-") else fragment
            if wanted not in anchors and wanted.lower() not in {anchor.lower() for anchor in anchors}:
                errors.append(f"{source}:{line}: missing heading #{fragment} in {target}")

    for error in errors:
        print(error, file=sys.stderr)
    checked = len(sources)
    print(f"check-docs: checked {checked} Markdown file(s); {len(errors)} error(s)")
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
