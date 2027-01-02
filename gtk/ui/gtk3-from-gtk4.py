#!/usr/bin/env python3
# This file Copyright © Mnemosaic LLC.
# It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
# or any future license endorsed by Mnemosaic LLC.
# License text can be found in the licenses/ folder.

# Writes the GTK 3 version of a GTK 4 .ui file: gtk3-from-gtk4.py IN OUT
#
# Each GTK 4 construct the client's .ui files use maps to the GTK 3 one that looks the same.
# What GTK 3 needs and GTK 4 lacks goes in a comment, which GtkBuilder ignores:
#   <!-- gtk3: <property name="ypad">6</property> -->
# The comment's XML is added where the comment is, after the conversion.
#
# A comment can also put its object in another one, e.g. a label in one that gets clicks:
#   <!-- gtk3-parent: GtkEventBox -->

import sys
import xml.etree.ElementTree as ET

# GTK 3 hides widgets that don't set `visible`; these are toplevels, which the client shows, or not widgets
NOT_SHOWN = {'GtkWindow', 'GtkDialog', 'GtkApplicationWindow', 'GtkSizeGroup', 'GtkTreeSelection', 'GtkTreeViewColumn', 'GtkCellRendererText'}
# GTK 4's `can-focus` is whether focus may enter the children, which GTK 3 always allows;
# the rest are GTK 4 only, or dropped to keep GTK 3's look
DROPPED = {'can-focus', 'focus-widget', 'tab-behavior', 'wide-handle', 'resize-start-child'}
GRID_PACKING = {'column': 'left-attach', 'row': 'top-attach', 'column-span': 'width', 'row-span': 'height'}
ICON_SIZES = {'normal': '1', 'large': '3'}


def prop(name, text):
    e = ET.Element('property', name=name)
    e.text = text
    return e


def props(obj):
    return {p.get('name'): p for p in obj.findall('property')}


def child(obj, **attrs):
    c = ET.Element('child', attrs)
    c.append(obj)
    return c


def replace(parent, old, new_elements):
    idx = list(parent).index(old)
    parent[idx : idx + 1] = new_elements


def convert_child_properties(obj):
    # <property name="child"><object/></property> -> <child><object/></child>
    for p in obj.findall('property'):
        sub = p.find('object')
        if sub is not None:
            replace(obj, p, [child(sub)])


def convert_notebook(obj):
    # GtkNotebookPage -> the page and its tab as two children
    for c in obj.findall('child'):
        page = c.find("object[@class='GtkNotebookPage']")
        if page is None:
            continue
        pp = props(page)
        tab = child(pp['tab'].find('object'), type='tab')
        ET.SubElement(tab, 'packing').append(prop('tab-fill', 'False'))
        replace(obj, c, [child(pp['child'].find('object')), tab])


def convert_toolbar(obj):
    # a box styled as a toolbar -> GtkToolbar
    # a button holding an icon and a label -> an important tool button, which shows both
    obj.set('class', 'GtkToolbar')
    obj.remove(props(obj)['css-classes'])
    obj.append(prop('show-arrow', 'False'))
    for c in obj.findall('child'):
        item = c.find('object')
        cls = item.get('class')
        if cls == 'GtkSeparator':
            item.set('class', 'GtkSeparatorToolItem')
            for p in item.findall('property'):
                item.remove(p)
        elif cls in ('GtkButton', 'GtkToggleButton'):
            item.set('class', 'GtkToolButton' if cls == 'GtkButton' else 'GtkToggleToolButton')
            content = item.find('child')
            if content is not None:
                item.remove(content)
                label = props(content.find(".//object[@class='GtkLabel']"))
                item.extend([prop('is-important', 'True'), label['label'], label['use-underline']])
                item.append(props(content.find(".//object[@class='GtkImage']"))['icon-name'])
        else:
            tool_item = ET.Element('object', {'class': 'GtkToolItem'})
            tool_item.append(child(item))
            replace(c, item, [tool_item])
            ET.SubElement(c, 'packing').append(prop('homogeneous', 'True'))


def convert_list_view(obj):
    # GTK 3's torrent list is a tree view whose one column the client fills with a cell renderer
    obj.set('class', 'GtkTreeView')
    obj.extend([prop('headers-visible', 'False'), prop('fixed-height-mode', 'True')])
    selection = ET.Element('object', {'class': 'GtkTreeSelection', 'id': obj.get('id') + '_selection'})
    selection.append(prop('mode', 'multiple'))
    obj.append(child(selection, **{'internal-child': 'selection'}))
    column = ET.Element('object', {'class': 'GtkTreeViewColumn', 'id': obj.get('id') + '_column'})
    column.extend([prop('resizable', 'True'), prop('sizing', 'fixed')])
    obj.append(child(column))


def convert_dialog(obj):
    # GTK 3 nests the action area, a button box, in the content area,
    # and pads the dialog with a border instead of the content's CSS margin
    content = obj.find("child[@internal-child='content_area']")
    content.set('internal-child', 'vbox')
    box = content.find('object')
    for p in box.findall('property'):
        if p.get('name') in ('css-classes', 'vexpand'):
            box.remove(p)
    actions = obj.find("child[@internal-child='action_area']")
    obj.remove(actions)
    box.append(actions)
    buttons = actions.find('object')
    buttons.set('class', 'GtkButtonBox')
    halign = props(buttons).get('halign')
    for p in buttons.findall('property'):
        buttons.remove(p)
    buttons.insert(0, prop('layout-style', 'center' if halign is not None and halign.text == 'center' else 'end'))
    # GTK 3's GtkButtonBox lays out secondary action widgets (such as Help) on its own,
    # so GtkFixed spacers from GTK 4 boxes must be stripped; only GtkButton children take can-default.
    for c in list(buttons.findall('child')):
        sub = c.find('object')
        if sub is not None and sub.get('class') == 'GtkFixed':
            buttons.remove(c)
        elif sub is not None and sub.get('class') == 'GtkButton':
            sub.append(prop('can-default', 'True'))
    obj.insert(0, prop('border-width', '6'))
    obj.append(prop('type-hint', 'dialog'))


def convert_properties(obj):
    cls = obj.get('class')
    for p in obj.findall('property'):
        name = p.get('name')
        if name in DROPPED:
            obj.remove(p)
        elif name == 'focusable':
            p.set('name', 'can-focus')
        elif name == 'css-classes':
            style = ET.Element('style')
            style.extend(ET.Element('class', name=c) for c in p.text.split())
            replace(obj, p, [style])
        elif name == 'has-frame' and cls == 'GtkScrolledWindow':
            p.set('name', 'shadow-type')
            p.text = 'in' if p.text == '1' else 'none'
        elif name == 'has-frame':
            p.set('name', 'relief')
            p.text = 'normal' if p.text == '1' else 'none'
        elif name == 'icon_size':
            p.text = ICON_SIZES[p.text]
    if cls == 'GtkScale' and 'draw-value' not in props(obj):
        obj.append(prop('draw-value', 'False'))
    if cls not in NOT_SHOWN and 'visible' not in props(obj):
        obj.insert(0, prop('visible', 'True'))


def convert_object(obj, parent_child, radio_groups):
    cls = obj.get('class')
    if cls == 'GtkDialog':
        convert_dialog(obj)
    elif cls == 'GtkNotebook':
        convert_notebook(obj)
    elif cls == 'GtkListView':
        convert_list_view(obj)
    elif cls == 'GtkBox' and 'toolbar' in props(obj).get('css-classes', prop('', '')).text.split():
        convert_toolbar(obj)
    elif cls == 'GtkCheckButton' and ('group' in props(obj) or obj.get('id') in radio_groups):
        obj.set('class', 'GtkRadioButton')

    convert_child_properties(obj)
    convert_properties(obj)

    # <relation name="x">target</relation> -> <relation type="x" target="target"/>
    for rel in obj.findall('accessibility/relation'):
        rel.attrib = {'type': rel.get('name'), 'target': rel.text.strip()}
        rel.text = None

    # a grid child's <layout> inside it -> <packing> beside it
    layout = obj.find('layout')
    if layout is not None:
        obj.remove(layout)
        packing = ET.SubElement(parent_child, 'packing')
        packing.extend(prop(GRID_PACKING[p.get('name')], p.text) for p in layout)

    for c in obj.findall('child'):
        for sub in c.findall('object'):
            convert_object(sub, c, radio_groups)
            wrap_in_gtk3_parent(sub, c)


def wrap_in_gtk3_parent(obj, parent_child):
    prefix = 'gtk3-parent:'
    for e in obj:
        if e.tag is ET.Comment and e.text.strip().startswith(prefix):
            parent = ET.Element('object', {'class': e.text.strip().removeprefix(prefix).strip()})
            parent.extend([prop('visible', 'True'), child(obj)])
            replace(parent_child, obj, [parent])
            return


def apply_gtk3_comments(element):
    for e in list(element):
        if e.tag is not ET.Comment:
            apply_gtk3_comments(e)
            continue
        text = e.text.strip()
        replace(element, e, list(ET.fromstring(f'<x>{text.removeprefix("gtk3:")}</x>')) if text.startswith('gtk3:') else [])


def main(src, dst):
    root = ET.parse(src, ET.XMLParser(target=ET.TreeBuilder(insert_comments=True))).getroot()
    for req in root.findall('requires'):
        req.attrib = {'lib': 'gtk+', 'version': '3.24'}
    radio_groups = {p.text for p in root.iter('property') if p.get('name') == 'group'}
    for top in root.findall('object') + root.findall('template'):
        convert_object(top, None, radio_groups)
    apply_gtk3_comments(root)
    tree = ET.ElementTree(root)
    ET.indent(tree)
    tree.write(dst, encoding='UTF-8', xml_declaration=True)


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
