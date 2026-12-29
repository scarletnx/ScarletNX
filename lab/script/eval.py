import json, sys, subprocess
model=sys.argv[1]; items=json.load(open('set.json'))
out=subprocess.run([sys.executable,'-I','classify.py',model]+['scan/%s.json'%x['id'] for x in items],capture_output=True,text=True).stdout.splitlines()
ok=0; rows=[]
for x,l in zip(items,out):
    d=json.loads(l); got=(d.get('answer') or {}).get('category', 'ERROR')
    ok+= got==x['label']; rows.append({'id':x['id'],'label':x['label'],'got':got,'s':d.get('s')})
json.dump(rows,open('eval-%s.json'%model.replace('/','_').replace(':','_'),'w'))
print(model, ok, '/', len(items), 'mean s', round(sum(r['s'] or 0 for r in rows)/len(rows),1))
for r in rows:
    if r['got']!=r['label']: print('   wrong:', r['label'], '->', r['got'])
