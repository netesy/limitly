import json,sys
req=json.load(sys.stdin)
resp={"edits":[{"file":"errtest/test.lm","startLine":2,"startColumn":5,"endLine":2,"endColumn":12,"replacement":"print"}],"cost_usd":0.001}
print(json.dumps(resp))
