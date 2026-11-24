"""Focused host test against an SDK with initial-registration patch applied."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('sdk',type=Path)
a=p.parse_args()
source=(a.sdk/'src/codegen/function_graph.cpp').read_text()
# Extract complete definitions by brace matching, preserving exact method bodies.
signatures=['FunctionNode::FunctionNode(', 'void FunctionNode::addTailCall(',
            'void FunctionNode::addUnresolvedJump(', 'bool FunctionNode::tryResolveAgainst(',
            'FunctionNode* FunctionGraph::addFunction(', 'void FunctionGraph::notifyFunctionAdded(', 'void FunctionGraph::addUnresolvedJumpToFunction(', 'FunctionNode* FunctionGraph::getFunction(', 'bool FunctionGraph::isImport(', 'void FunctionNode::addCall(', 'bool FunctionGraph::removeFunction(']
methods=[]
for signature in signatures:
    start=source.index(signature)
    opening=source.index('{',start)
    # Constructor contains no braced member initializer other than its body.
    depth=1;end=opening+1
    while depth:
        depth+=(source[end]=='{')-(source[end]=='}');end+=1
    methods.append(source[start:end])
with tempfile.TemporaryDirectory() as d:
    temp=Path(d)
    (temp/'registration_methods.inc').write_text('\n'.join(methods))
    subprocess.run(['g++','-std=c++20','-O2','-I'+str(a.sdk/'include'),'-I'+d,
                    str(Path(__file__).with_name('test_registration.cpp')),
                    '-o',str(temp/'test')],check=True)
    subprocess.run([str(temp/'test')],check=True,timeout=10)
