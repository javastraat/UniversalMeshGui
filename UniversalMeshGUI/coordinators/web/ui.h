// ui.h — script shared by the web pages, served as /ui.js: windows inside the page instead of browser popups, and login

#ifndef WEB_UI_H
#define WEB_UI_H

static const char UI_JS[] PROGMEM = R"rawliteral(
// Window inside the page. Resolves to the field values, or null when cancelled.
// o: {title, text, fields:[{name,label,type,value,auto}], ok, cancel (false = cannot be closed), danger, submit}
// submit(values) runs on OK; the text it returns is shown as an error and the window stays open.
function modal(o){
  return new Promise(done=>{
    const el=(tag,cls,text)=>{const e=document.createElement(tag);if(cls)e.className=cls;if(text)e.textContent=text;return e;};
    const dlg=el('dialog','modal'), form=el('form'), err=el('div','modal-err'), row=el('div','modal-buttons');
    form.appendChild(el('h3','',o.title));
    if(o.text) form.appendChild(el('p','modal-text',o.text));
    const inputs={};
    (o.fields||[]).forEach(f=>{
      const l=el('label','field',f.label), i=el('input','sel');
      i.type=f.type||'text'; i.name=f.name; i.value=f.value||''; i.autocomplete=f.auto||'off'; i.required=true;
      i.autocapitalize='none'; inputs[f.name]=i; l.appendChild(i); form.appendChild(l);
    });
    form.appendChild(err);
    const close=v=>{dlg.close();dlg.remove();done(v);};
    if(o.cancel!==false){
      const c=el('button','btn btn-secondary',o.cancel||'Cancel'); c.type='button'; c.onclick=()=>close(null); row.appendChild(c);
    }
    const ok=el('button','btn '+(o.danger?'btn-danger':'btn-primary'),o.ok||'OK'); ok.type='submit'; row.appendChild(ok);
    form.appendChild(row);
    form.onsubmit=async e=>{
      e.preventDefault();
      const v={}; for(const k in inputs) v[k]=inputs[k].value;
      if(o.submit){
        ok.disabled=true; err.textContent='';
        let bad; try{ bad=await o.submit(v); }catch(x){ bad='No answer from the coordinator'; }
        ok.disabled=false;
        if(bad){ err.textContent=bad; return; }
      }
      close(v);
    };
    dlg.addEventListener('cancel',e=>{e.preventDefault();if(o.cancel!==false)close(null);});
    dlg.appendChild(form); document.body.appendChild(dlg); dlg.showModal();
    const first=form.querySelector('input')||(o.danger&&row.firstChild)||ok; first.focus();
  });
}
const confirmModal=(title,text,ok,danger)=>modal({title,text,ok,danger}).then(v=>v!==null);
const infoModal=(title,text)=>modal({title,text,cancel:false});

// Login: a request that needs one is answered with 401. Ask here, then send the request again.
const fetch_=window.fetch.bind(window);
const postJson=(url,body)=>fetch_(url,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
const errorOf=async r=>{ if(r.ok) return null; const d=await r.json().catch(()=>({})); return d.error||('Error '+r.status); };
let login_=null;
function askLogin(first,canCancel){
  const user={name:'user',label:'Name',value:first?'admin':'',auto:'username'};
  if(!first) return modal({title:'Log in',ok:'Log in',cancel:canCancel?'Cancel':false,
    fields:[user,{name:'password',label:'Password',type:'password',auto:'current-password'}],
    submit:async v=>errorOf(await postJson('/api/login',v))});
  return modal({title:'Choose a password',ok:'Save',cancel:false,
    text:'This coordinator has no login yet. Choose one: it is needed for this page, for settings and for new firmware.',
    fields:[user,{name:'password',label:'Password (8 characters or more)',type:'password',auto:'new-password'},
            {name:'again',label:'Password again',type:'password',auto:'new-password'}],
    submit:async v=>v.password!==v.again?'The passwords are not the same':errorOf(await postJson('/api/setup',{user:v.user,password:v.password}))});
}
window.fetch=async(url,opt)=>{
  const ask=!!(opt&&opt.method&&opt.method!=='GET')||url==='/api/session'||url==='/api/discover';   // something the user clicked on
  if(login_&&!ask) throw new Error('login needed');                          // refreshes wait for the login
  const r=await fetch_(url,opt);
  if(r.status!==401) return r;
  const why=await r.clone().json().catch(()=>({}));
  if(!login_) login_=askLogin(why.error==='setup',ask).finally(()=>{login_=null;});
  if(await login_===null) return r;
  const again={...opt}; delete again.signal;
  return fetch_(url,again);
};
)rawliteral";

#endif // WEB_UI_H
