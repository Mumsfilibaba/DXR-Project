# Writes Runtime/Formats/FormatUSD/USDSchemaTables.h: the typed and API schemas OpenUSD 26.03's schema registry holds with the schema libraries
# Blender 5.2 ships, each typed schema's bases and built-in API schemas, each API schema's kind and the ones it includes, and every
# property their prim definitions give with its value type and variability. Run with Blender 5.2's Python:
# python -I write_usd_schema_tables.py <USDSchemaTables.h>
import sys
from pxr import Usd, Tf, Sdf

registry = Usd.SchemaRegistry()
typed = Tf.Type.FindByName('UsdTyped')

def name_of(schema_type):
    return Usd.SchemaRegistry.GetSchemaTypeName(schema_type)

def text(value):
    return 'TEXT("' + value + '")'

typed_rows, api_rows, property_rows = [], [], []

def add_properties(schema, definition):
    for name in sorted(definition.GetPropertyNames()):
        attribute = definition.GetAttributeDefinition(name)
        if attribute:
            uniform = 'true' if attribute.GetVariability() == Sdf.VariabilityUniform else 'false'
            property_rows.append(f'    {{ {text(schema)}, {text(name)}, {text(str(attribute.GetTypeName()))}, {uniform}, false }},')
        else:
            property_rows.append(f'    {{ {text(schema)}, {text(name)}, {text("")}, false, true }},')

typed_rows.append(f'    {{ {text("Typed")}, false, {text("")}, {text("")} }},')
for schema_type in sorted(typed.GetAllDerivedTypes(), key=name_of):
    name = name_of(schema_type)
    if not name:
        continue
    bases, base = [], schema_type
    while base.baseTypes and base != typed:
        base = base.baseTypes[0]
        if name_of(base):
            bases.append(name_of(base))
    definition = registry.FindConcretePrimDefinition(name)
    builtins = list(definition.GetAppliedAPISchemas()) if definition else []
    concrete = 'true' if Usd.SchemaRegistry.IsConcrete(schema_type) else 'false'
    typed_rows.append(f'    {{ {text(name)}, {concrete}, {text(" ".join(bases))}, {text(" ".join(builtins))} }},')
    if definition:
        add_properties(name, definition)

kinds = {'SingleApplyAPI': 'SingleApply', 'MultipleApplyAPI': 'MultipleApply'}
for schema_type in sorted(Tf.Type.FindByName('UsdAPISchemaBase').GetAllDerivedTypes(), key=name_of):
    name = name_of(schema_type)
    if not name:
        continue
    kind = kinds.get(str(Usd.SchemaRegistry.GetSchemaKind(schema_type)).split('.')[-1], 'NonApplied')
    definition = registry.FindAppliedAPIPrimDefinition(name)
    builtins = [entry for entry in (definition.GetAppliedAPISchemas() if definition else []) if entry != name and entry != name + ':__INSTANCE_NAME__']
    api_rows.append(f'    {{ {text(name)}, EUSDAPISchemaKind::{kind}, {text(" ".join(builtins))} }},')
    if definition:
        add_properties(name, definition)

header = f'''#pragma once
#include "FormatUSD/USDSchemas.h"

// Written by Tests/SourceFormats/SourceFormats-Tests/Fixtures/USD/write_usd_schema_tables.py from OpenUSD 26.03's schema registry, with the
// schema libraries Blender 5.2 ships (Apache 2.0 modified, Copyright Pixar, see LICENSE-OpenUSD.md)

static constexpr FUSDTypedSchema TypedSchemas[] =
{{
{chr(10).join(typed_rows)}
}};

static constexpr FUSDAPISchema APISchemas[] =
{{
{chr(10).join(api_rows)}
}};

static constexpr FUSDSchemaProperty SchemaProperties[] =
{{
{chr(10).join(property_rows)}
}};
'''
open(sys.argv[1], 'w', newline='\n').write(header)
print(len(typed_rows), 'typed', len(api_rows), 'API', len(property_rows), 'properties')
