"""Write APFS B-trees: a new one from sorted records, or changes to a few records of an existing one.

Node sizes, table-of-contents sizes and flags follow what macOS 27 writes itself; the format is described in
Apple's "Apple File System Reference". Every node written goes into a block that was free before, so the old tree
stays readable until a new checkpoint points at the new one.
"""
from __future__ import annotations

import struct
from typing import Callable, NamedTuple

from apfs_read import (BLOCK, BTREE, BTREE_NODE, NODE_FIXED, NODE_LEAF, NODE_ROOT, OBJECT, PHYSICAL, ApfsError,
                       Container, Node, seal)

HEADER, INFO = 56, 40
ROOM = BLOCK - HEADER - INFO  # what fits a root node, used for every node


class Kind(NamedTuple):
    """What tells one kind of tree from another."""
    subtype: int
    flags: int
    storage: int = PHYSICAL
    key_size: int = 0  # 0: keys and values of any length
    value_size: int = 0
    leaf_toc: int = 0
    index_toc: int = 0


FILES = Kind(14, 66, storage=0)
EXTENTS = Kind(15, 82)
SNAPSHOTS = Kind(16, 82)
OBJECTS = Kind(11, 18, PHYSICAL, 16, 16, 448, 576)
FREE_QUEUE = Kind(9, 14, 0x80000000, 16, 8, 576, 576)


def node_block(kind: Kind, oid: int, xid: int, level: int, items: list, info: tuple | None) -> bytes:
    """One node; info is the (longest key, longest value, keys, nodes) of a root node and None for any other."""
    fixed, root = bool(kind.key_size), info is not None
    toc_len = _toc_size(kind, level, len(items))
    block = bytearray(BLOCK)
    keys, end = HEADER + toc_len, BLOCK - (INFO if root else 0)
    key_at = value_at = 0
    for i, (key, value) in enumerate(items):
        value_at += len(value)
        if fixed:
            struct.pack_into("<HH", block, HEADER + 4 * i, key_at, value_at)
        else:
            struct.pack_into("<HHHH", block, HEADER + 8 * i, key_at, len(key), value_at, len(value))
        block[keys + key_at:keys + key_at + len(key)] = key
        block[end - value_at:end - value_at + len(value)] = value
        key_at += len(key)
    free = end - keys - key_at - value_at
    if free < 0 or len(items) * (4 if fixed else 8) > toc_len:
        raise ApfsError("too many records for a B-tree node")
    flags = (NODE_ROOT if root else 0) | (0 if level else NODE_LEAF) | (NODE_FIXED if fixed else 0)
    struct.pack_into("<8xQQII", block, 0, oid, xid, kind.storage | (BTREE if root else BTREE_NODE), kind.subtype)
    struct.pack_into("<HHIHHHHHHHH", block, OBJECT, flags, level, len(items), 0, toc_len, key_at, free,
                     0xFFFF, 0, 0xFFFF, 0)
    if root:
        struct.pack_into("<IIIIIIQQ", block, BLOCK - INFO, kind.flags, BLOCK, kind.key_size, kind.value_size, *info)
    return seal(block)


def _toc_size(kind: Kind, level: int, count: int) -> int:
    if kind.key_size:
        return kind.index_toc if level else kind.leaf_toc
    return max(8, (count + 7) // 8 * 8) * 8


def _split(kind: Kind, level: int, items: list) -> list:
    """The items in runs that fit one node each; at least one run."""
    runs, run, used = [], [], 0
    for key, value in items:
        size = len(key) + len(value)
        toc = _toc_size(kind, level, len(run) + 1)
        if toc + used + size > ROOM or kind.key_size and 4 * (len(run) + 1) > toc:
            runs.append(run)
            run, used = [], 0
        run.append((key, value))
        used += size
    return runs + [run]


def _longest(kind: Kind, items: list) -> tuple:
    if kind.key_size:
        return kind.key_size, kind.value_size
    return max((len(k) for k, _ in items), default=0), max((len(v) for _, v in items), default=0)


class Target(NamedTuple):
    """Where nodes go: allocate(wanted object id or None) -> (object id, block number)."""
    allocate: Callable
    write: Callable
    xid: int


def build(kind: Kind, items: list, target: Target) -> tuple:
    """Write a tree with these sorted records; returns (object id of the root, number of nodes)."""
    longest, keys, nodes, level = _longest(kind, items), len(items), 0, 0
    while True:
        runs, above = _split(kind, level, items), []
        nodes += len(runs)
        for run in runs:
            oid, number = target.allocate(None)
            info = (*longest, keys, nodes) if len(runs) == 1 else None
            target.write(number, node_block(kind, oid, target.xid, level, run, info))
            if info:
                return oid, nodes
            above.append((run[0][0], struct.pack("<Q", oid)))
        items, level = above, level + 1


class Edit:
    """Changes to an existing tree; only the nodes on the way to a changed record are written again.

    changes is {key: value, or None to remove the record}. order(key) sorts the keys, address(object id) finds a
    child. Afterwards root is the object id of the root, replaced holds the blocks that are no longer used, and
    nodes is the number of nodes the tree has now.
    """

    def __init__(self, container: Container, kind: Kind, root: int, changes: dict, order: Callable,
                 address: Callable, target: Target) -> None:
        self.container, self.kind, self.order, self.address, self.target = container, kind, order, address, target
        self.replaced: set = set()
        top = self._node(address(root), (0, 0))
        _, _, _, _, key_len, value_len, self.keys, self.nodes = top.info
        added = _longest(kind, [(k, v) for k, v in changes.items() if v is not None])
        items = self._items(top, sorted(((order(k), k, v) for k, v in changes.items()), key=lambda c: c[0]))
        level = top.level
        while len(runs := _split(kind, level, items)) > 1:
            items, level = [(run[0][0], struct.pack("<Q", self._write(None, level, run))) for run in runs], level + 1
            self.nodes += len(runs)
        self.root, number = target.allocate(root)
        info = (max(key_len, added[0]), max(value_len, added[1]), self.keys, self.nodes)
        target.write(number, node_block(kind, self.root, target.xid, level, items, info))

    def _node(self, number: int, sizes: tuple) -> Node:
        self.replaced.add(number)
        return Node(self.container.object(number, BTREE, BTREE_NODE), sizes)

    def _write(self, oid: int | None, level: int, run: list) -> int:
        oid, number = self.target.allocate(oid)
        self.target.write(number, node_block(self.kind, oid, self.target.xid, level, run, None))
        return oid

    def _items(self, node: Node, changes: list) -> list:
        """The node's records after the changes, all of which belong into it or below it."""
        if node.leaf:
            merged = {self.order(k): (k, v) for k, v in node.items}
            for place, key, value in changes:
                present = place in merged
                if value is None:
                    if not present:
                        raise ApfsError("a record to remove isn't there")
                    del merged[place]
                    self.keys -= 1
                else:
                    merged[place] = (key, value)
                    self.keys += not present
            return [merged[place] for place in sorted(merged)]
        items, at = [], 0
        for i, (key, value) in enumerate(node.items):
            first = at
            limit = self.order(node.items[i + 1][0]) if i + 1 < len(node.items) else None
            while at < len(changes) and (limit is None or changes[at][0] < limit):
                at += 1
            if first == at:
                items.append((key, value))
                continue
            oid = struct.unpack_from("<Q", value)[0]
            child = self._node(self.address(oid), node.sizes)
            below = self._items(child, changes[first:at])
            self.nodes -= 1
            if below:
                for j, run in enumerate(_split(self.kind, child.level, below)):
                    items.append((run[0][0], struct.pack("<Q", self._write(None if j else oid, child.level, run))))
                    self.nodes += 1
        return items
