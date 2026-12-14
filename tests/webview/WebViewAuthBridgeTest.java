// Copyright (C) 2026 The Gesher Authors; All rights reserved.
package com.gesher.app.webview;
import java.util.*;
import org.json.*;

/** Production coordinator; only CDP transport, scheduling and app prompts are boundaries. */
public final class WebViewAuthBridgeTest {
 static int checks;
 static void check(boolean value,String reason){checks++;if(!value)throw new AssertionError(reason);}
 static JSONObject object(Object... values)throws Exception {JSONObject x=new JSONObject();for(int i=0;i<values.length;i+=2)x.put((String)values[i],values[i+1]);return x;}
 static final class Queue implements WebViewAuthBridge.Scheduler {
  ArrayDeque<Runnable> work=new ArrayDeque<>(); ArrayList<Runnable> deadlines=new ArrayList<>(); ArrayList<Long> delays=new ArrayList<>();
  public void post(Runnable r){work.add(r);} public void later(Runnable r,long delay){deadlines.add(r);delays.add(delay);}
  void pump(){int limit=1000;while(!work.isEmpty()){check(--limit>0,"Coordinator scheduling loop");work.remove().run();}}
 }
 static final class Call {
  final Port port;final String session,method;final JSONObject params;final long token;boolean taken;
  Call(Port p,String s,String m,String j,long t){port=p;session=s;method=m;token=t;try{params=new JSONObject(j);}catch(Exception e){throw new AssertionError(e);}}
  JSONObject dispatch()throws Exception {String expression=params.optString("expression");if(!expression.startsWith("globalThis.gesherAuthDispatch("))return null;return new JSONObject(expression.substring(expression.indexOf('(')+1,expression.lastIndexOf(')')));}
 }
 static final class Port implements WebViewAuthBridge.Transport {
  final Fixture f;final List<Boolean> ready=new ArrayList<>();final Map<String,String> nativeSessions=new HashMap<>();WebViewAuthBridge.Endpoint endpoint;
  final List<WebViewAuthBridge.Reply> replies=new ArrayList<>();
  Port(Fixture f){this.f=f;endpoint=new WebViewAuthBridge.Endpoint(this,f.queue,(url,host,realm,reply)->replies.add(reply));}
  public void command(String session,String method,String params,long token){f.calls.add(new Call(this,session,method,params,token));}
  public void session(String session,String target){f.sessions.add(session+":"+target);if(target.isEmpty())nativeSessions.remove(session);else nativeSessions.put(session,target);}
  public void ready(boolean value){ready.add(value);}
  final List<String> reasons=new ArrayList<>();
  public void unavailable(String reason){reasons.add(reason);ready(false);}
 }
 static final class Fixture implements AutoCloseable {
  final Queue queue=new Queue();final List<Call> calls=new ArrayList<>();final List<String> sessions=new ArrayList<>();
  final Port a=new Port(this),b=new Port(this);String session="session-1",binding,epoch,channel;int context=77;
  Call take(String method)throws Exception {for(Call c:calls)if(!c.taken&&c.token>0&&c.method.equals(method)){c.taken=true;return c;}throw new AssertionError("Missing CDP command "+method);}
  void answer(Call c,JSONObject result){c.port.endpoint.event(c.token,0,c.method,result.toString(),c.session);queue.pump();}
  void event(Port sender,String method,JSONObject event,String session){sender.endpoint.event(0,0,method,event.toString(),session);queue.pump();}
  void start()throws Exception {
   a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);queue.pump();
   answer(take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   handshake();
   b.endpoint.installed(0,WebViewAuthBridge.EXTENSION);queue.pump();
   answer(take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-B")));
   acknowledgeEvaluations();message("registered","target-B",null);check(b.ready.contains(true),"Second native target not registered");
  }
  void handshake()throws Exception {handshake(false);}
  void handshake(boolean delayedListeners)throws Exception {
   answer(take("Target.setDiscoverTargets"),object());
   answer(take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   answer(take("Target.attachToTarget"),object("sessionId",session));
   event(a,"Runtime.executionContextCreated",object("context",object("id",context,"origin","chrome-extension://"+WebViewAuthBridge.EXTENSION,"auxData",object("isDefault",true))),session);
   answer(take("Runtime.enable"),object());
   Call add=take("Runtime.addBinding");binding=add.params.getString("name");answer(add,object());
   Call hello=take("Runtime.evaluate");JSONObject command=hello.dispatch();check(command.getString("op").equals("hello"),"Worker handshake missing hello");
   epoch=command.getString("epoch");channel=command.optString("channel");
   if(delayedListeners){
    int timeouts=Collections.frequency(queue.delays,10000L);
    answer(hello,object("result",object("type","object","value",object("ready",false,
            "reason","listener-onBeforeRequest-unavailable"))));
    check(a.ready.isEmpty(),"Incomplete worker listeners released a native target");
    check(queue.delays.get(queue.delays.size()-1)==100L,"Incomplete listeners were not retried promptly");
    queue.deadlines.remove(queue.deadlines.size()-1).run();queue.pump();
    hello=take("Runtime.evaluate");
    check(hello.dispatch().getString("op").equals("hello"),"Listener retry did not repeat the handshake");
    check(Collections.frequency(queue.delays,10000L)==timeouts,"Listener retry extended the handshake deadline");
   }
   answer(hello,object("result",object("type","boolean","value",true)));
   message("ready",null,null);acknowledgeEvaluations();message("registered","target-A",null);check(a.ready.contains(true),"Native target released before registration");
  }
  void acknowledgeEvaluations()throws Exception {
   for(Call c:new ArrayList<>(calls))if(!c.taken&&c.token>0&&c.method.equals("Runtime.evaluate")){c.taken=true;answer(c,object("result",object("type","boolean","value",true)));}
  }
  JSONObject auth(String target,String ticket)throws Exception {return object("version",1,"channel",channel,"epoch",epoch,"event","auth","targetId",target,"generation","0","ticket",ticket,"requestId","request-"+ticket,"url","https://same.invalid/file","host","same.invalid","realm","same","scheme","basic");}
  void binding(Port sender,JSONObject payload,String eventSession,int eventContext,String bindingName)throws Exception {
   event(sender,"Runtime.bindingCalled",object("name",bindingName,"executionContextId",eventContext,"payload",payload.toString()),eventSession);
  }
  void message(String kind,String target,String ticket)throws Exception {
   JSONObject value=object("version",1,"channel",channel,"epoch",epoch,"event",kind);if(target!=null)value.put("targetId",target);if(ticket!=null)value.put("ticket",ticket);
   binding(a,value,session,context,binding);
  }
  long count(String method){long n=0;for(Call c:calls)if(c.method.equals(method))n++;return n;}
  List<Call> detaches(String session){List<Call> found=new ArrayList<>();for(Call c:calls)if(c.method.equals("Target.detachFromTarget")&&c.params.optString("sessionId").equals(session))found.add(c);return found;}
  long responses()throws Exception {long n=0;for(Call c:calls){JSONObject d=c.dispatch();if(d!=null&&d.optString("op").equals("respond"))n++;}return n;}
  public void close(){a.endpoint.close();b.endpoint.close();queue.pump();}
 }
 static void identity()throws Exception {
  try(Fixture f=new Fixture()){f.start();JSONObject auth=f.auth("target-A","one");
   f.binding(f.b,auth,f.session,f.context,f.binding);f.binding(f.a,auth,"page-session",f.context,f.binding);
   f.binding(f.a,auth,f.session,f.context+1,f.binding);f.binding(f.a,auth,f.session,f.context,"pageBinding");
   JSONObject stale=new JSONObject(auth.toString()).put("epoch","stale");f.binding(f.a,stale,f.session,f.context,f.binding);
   if(!f.channel.isEmpty())f.binding(f.a,new JSONObject(auth.toString()).put("channel","foreign"),f.session,f.context,f.binding);
   check(f.a.replies.isEmpty()&&f.b.replies.isEmpty(),"Untrusted session/context/epoch/channel prompted the app");
   f.binding(f.a,auth,f.session,f.context,f.binding);f.binding(f.a,f.auth("target-B","two"),f.session,f.context,f.binding);
   check(f.a.replies.size()==1&&f.b.replies.size()==1,"Identical URLs lost exact target ownership");
   f.a.replies.get(0).answer(true,"alice","secret-A");f.b.replies.get(0).answer(false,"","");f.queue.pump();check(f.responses()==2,"Independent consent replies missing");
   f.a.replies.get(0).answer(true,"duplicate","duplicate");f.queue.pump();check(f.responses()==2,"Duplicate reply reused the ticket");
   f.binding(f.a,auth,f.session,f.context,f.binding);check(f.a.replies.size()==1,"Duplicate ticket delivered after reply");
  }
 }
 static void retirement()throws Exception {
  try(Fixture f=new Fixture()){f.start();f.binding(f.a,f.auth("target-A","one"),f.session,f.context,f.binding);
   WebViewAuthBridge.Reply old=f.a.replies.get(0);old.answer(true,"queued","queued");f.a.endpoint.stop();f.queue.pump();check(f.responses()==0,"Stop failed to retire a queued credential reply");
   old.answer(true,"late","late");f.queue.pump();check(f.responses()==0,"Late Stop reply resumed authentication");
   f.binding(f.a,f.auth("target-B","two"),f.session,f.context,f.binding);WebViewAuthBridge.Reply destroyed=f.b.replies.get(0);
   f.b.endpoint.close();destroyed.answer(true,"late","late");f.queue.pump();check(f.responses()==0,"Destroyed view resumed authentication");
  }
 }
 static void delayedStopEvent()throws Exception {
  try(Fixture f=new Fixture()){f.start();JSONObject emittedBeforeStop=f.auth("target-A","delayed");
   f.a.endpoint.stop();f.queue.pump();
   f.binding(f.a,emittedBeforeStop,f.session,f.context,f.binding);
   check(f.a.replies.isEmpty(),"Auth metadata queued before Stop presented a late consent prompt");
  }
 }
 static void restart()throws Exception {
  try(Fixture f=new Fixture()){f.start();f.binding(f.a,f.auth("target-A","old"),f.session,f.context,f.binding);
   WebViewAuthBridge.Reply reply=f.a.replies.get(0);String oldSession=f.session,oldEpoch=f.epoch;
   String oldBinding=f.binding,oldChannel=f.channel;
   f.event(f.a,"Runtime.executionContextsCleared",object(),oldSession);f.session="session-2";f.context=88;f.handshake();
   check(!f.binding.equals(oldBinding)&&!f.channel.equals(oldChannel),
           "A new worker admission reused identifiers that old asynchronous cleanup can retire");
   Call cleanup=f.calls.stream().filter(c->c.method.equals("Runtime.removeBinding"))
           .findFirst().orElseThrow(()->new AssertionError("Old binding cleanup missing"));
   check(cleanup.params.getString("name").equals(oldBinding),"Retirement targeted the replacement binding");
   f.binding(f.a,f.auth("target-A","late-binding"),f.session,f.context,oldBinding);
   check(f.a.replies.size()==1,"An old binding reached the replacement admission");
   reply.answer(true,"old","old");f.queue.pump();check(f.responses()==0,"Old worker context reply survived restart");
   JSONObject stale=f.auth("target-A","stale").put("epoch",oldEpoch);f.binding(f.a,stale,oldSession,77,f.binding);
   check(f.a.replies.size()==1,"Detached worker session created a new prompt");
  }
 }
 static void repeatedWorkerRestart()throws Exception {
  try(Fixture f=new Fixture()){f.start();
   for(int i=2;i<=11;i++){
    f.event(f.a,"Runtime.executionContextsCleared",object(),f.session);
    f.session="session-"+i;f.context=80+i;f.handshake();f.message("registered","target-B",null);
   }
   check(f.a.nativeSessions.size()==1&&f.a.nativeSessions.containsKey(f.session),
           "Worker restarts retained old native sessions beyond the eight-session transport bound");
  }
 }
 static void addingViewDuringRestart()throws Exception {
  try(Fixture f=new Fixture()){f.start();Port adding=new Port(f);
   try {
    adding.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();Call old=f.take("Target.getTargetInfo");
    f.event(f.a,"Runtime.executionContextsCleared",object(),f.session);
    f.answer(old,object("targetInfo",object("targetId","target-C")));
    f.session="session-recovered";f.context=91;f.handshake();
    check(adding.endpoint.target.equals("target-C"),"Outstanding view identity discovery was dropped during restart");
    f.acknowledgeEvaluations();f.message("registered","target-C",null);
    check(adding.ready.contains(true),"View waiting for identity stayed stuck after worker restart");
   } finally {adding.endpoint.close();f.queue.pump();}
  }
 }
 static void wakeAndWorkerOrigin()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray()));
   f.answer(f.take("ServiceWorker.enable"),object());
   f.answer(f.take("ServiceWorker.startWorker"),object());
   f.queue.deadlines.remove(1).run();f.queue.pump();
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",f.context,"origin",WebViewAuthBridge.WORKER)),f.session);
   f.answer(f.take("Runtime.enable"),object());
   Call add=f.take("Runtime.addBinding");f.binding=add.params.getString("name");f.answer(add,object());
   Call hello=f.take("Runtime.evaluate");JSONObject command=hello.dispatch();check(command.getString("op").equals("hello"),"Woken worker handshake missing hello");
   f.epoch=command.getString("epoch");f.channel=command.optString("channel");f.answer(hello,object("result",object("type","boolean","value",true)));
   f.message("ready",null,null);f.acknowledgeEvaluations();f.message("registered","target-A",null);
   check(f.a.ready.contains(true),"Woken worker with worker.js origin did not become ready");
  }
 }
 static void waitingWorker()throws Exception {
  for(boolean closing:List.of(false,true))try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   Call resume=f.take("Runtime.runIfWaitingForDebugger"), enable=f.take("Runtime.enable");
   check(resume.session.equals(f.session)&&resume.port.nativeSessions.get(f.session).equals("worker"),
       "Resume was not confined to the admitted worker session");
   check(resume.token<enable.token,"Resume waited for the possibly blocked Runtime enable");
   check(f.a.ready.isEmpty()&&f.a.replies.isEmpty(),"Resuming worker supplied readiness or consent");
   if(closing){f.a.endpoint.close();f.queue.pump();}
   f.answer(resume,object());
   check(f.count("Runtime.addBinding")==0,"Resume bypassed worker context validation");
   f.answer(enable,object());
   check(f.count("Runtime.addBinding")==0,"Enable without a context supplied a binding");
   check(Collections.frequency(f.queue.delays,10000L)==1,"Resume extended the handshake deadline");
  }
 }
 static void freshWorkerContext()throws Exception {
  try(Fixture f=new Fixture()){
   f.start();
   check(f.count("Runtime.disable")==0,"A fresh worker was disabled before its initial context discovery");
  }
  for(boolean closing:List.of(false,true))try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   check(f.count("Runtime.disable")==0,"A cold session started with an unnecessary Runtime reset");
   f.answer(f.take("Runtime.enable"),object());
   check(f.count("Runtime.disable")==0&&f.count("Runtime.addBinding")==0,
       "The Runtime completion bypassed asynchronous context discovery");
   Runnable discovery=f.queue.deadlines.remove(f.queue.deadlines.size()-1);
   if(closing){f.a.endpoint.close();f.queue.pump();}
   else f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",f.context,"origin",WebViewAuthBridge.WORKER)),f.session);
   discovery.run();f.queue.pump();
   check(f.count("Runtime.disable")==0,"A delivered context or retired owner caused a stale Runtime reset");
   if(closing)check(f.count("Runtime.addBinding")==0,"Context discovery revived a closed endpoint");
   else check(f.take("Runtime.addBinding").params.getInt("executionContextId")==f.context,
       "The delayed initial context was not used for the exact binding");
   check(Collections.frequency(f.queue.delays,10000L)==1,"Initial discovery extended the handshake deadline");
   check(f.a.replies.isEmpty(),"Context discovery supplied authentication consent");
  }
 }
 // A worker's Runtime may already be enabled before the native session owner
 // can receive its context event. Enabling it again cannot rediscover that
 // context; reset the exact session after discovery and await a fresh event.
 static void enabledWorkerContext()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   f.answer(f.take("Runtime.enable"),object());
   f.queue.deadlines.remove(f.queue.deadlines.size()-1).run();f.queue.pump();
   Call reset=f.take("Runtime.disable");
   check(reset.session.equals(f.session)&&f.a.nativeSessions.get(f.session).equals("worker"),
       "Runtime reset was not confined to the authenticated worker session");
   check(f.count("Runtime.enable")==1,"A second Runtime enable raced the reset completion");
   f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",12,"origin",WebViewAuthBridge.WORKER)),f.session);
   f.answer(reset,object());
   f.answer(f.take("Runtime.enable"),object());
   check(f.count("Runtime.addBinding")==0,"An event from before reset established the binding");
   f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",88,"origin","https://page.invalid")),f.session);
   f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",89,"origin",WebViewAuthBridge.WORKER)),"foreign-session");
   f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",90,"origin",WebViewAuthBridge.WORKER)),f.session);
   f.queue.deadlines.remove(f.queue.deadlines.size()-1).run();f.queue.pump();
   Call binding=f.take("Runtime.addBinding");
   check(binding.session.equals(f.session)&&binding.params.getInt("executionContextId")==90,
       "Reset accepted a stale, page or foreign-session context");
   check(f.a.replies.isEmpty()&&f.b.replies.isEmpty(),"Runtime recovery supplied authentication consent");
   check(Collections.frequency(f.queue.delays,10000L)==1,"Runtime recovery extended the handshake deadline");
  }
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   f.answer(f.take("Runtime.enable"),object());
   f.queue.deadlines.remove(f.queue.deadlines.size()-1).run();f.queue.pump();
   Call reset=f.take("Runtime.disable");
   f.a.endpoint.event(reset.token,0x80004005,reset.method,"{}",reset.session);f.queue.pump();
   check(f.count("Runtime.enable")==1&&f.a.reasons.size()==1&&f.a.reasons.get(0).startsWith("DevTools Runtime.disable failed"),
       "Failed worker reset continued with an unauthenticated context");
  }
 }
 // WebView2 131 can withhold ServiceWorker.startWorker's answer while the worker installs:
 // the target listing alone must carry the handshake forward.
 static void unansweredWake()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray()));
   f.take("ServiceWorker.enable");f.take("ServiceWorker.startWorker");
   check(f.queue.deadlines.size()==2,"Discovery waited for the wake answer");
   f.queue.deadlines.remove(1).run();f.queue.pump();
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",f.context,"origin",WebViewAuthBridge.WORKER)),f.session);
   f.answer(f.take("Runtime.enable"),object());
   Call add=f.take("Runtime.addBinding");f.binding=add.params.getString("name");f.answer(add,object());
   Call hello=f.take("Runtime.evaluate");JSONObject command=hello.dispatch();
   f.epoch=command.getString("epoch");f.channel=command.optString("channel");f.answer(hello,object("result",object("type","boolean","value",true)));
   f.message("ready",null,null);f.acknowledgeEvaluations();f.message("registered","target-A",null);
   check(f.a.ready.contains(true)&&f.a.reasons.isEmpty(),"Unanswered wake request stalled the worker handshake");
  }
 }
 // A listed target can still need active startup. This transport releases its
 // context only after the scoped startWorker request, whose reply never arrives.
 static void listedWorkerNeedsWake()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   // Attachment and Runtime setup must proceed without a wake acknowledgement.
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   Call enable=f.take("Runtime.enable");
   check(f.a.ready.isEmpty()&&f.a.replies.isEmpty(),"A listed worker supplied readiness or consent before startup");
   Call wake=f.take("ServiceWorker.startWorker");
   check(wake.session.isEmpty()&&wake.params.getString("scopeURL").equals("chrome-extension://"+WebViewAuthBridge.EXTENSION+"/"),
       "Existing-worker startup was not confined to the packaged extension scope");
   check(f.count("ServiceWorker.enable")==1&&f.count("ServiceWorker.startWorker")==1,
       "A listed worker was not woken exactly once for its handshake");
   // Neither ServiceWorker command is answered. The requested startup itself
   // supplies the worker context and allows the pending Runtime enable to finish.
   f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",f.context,"origin",WebViewAuthBridge.WORKER)),f.session);
   f.answer(enable,object());
   Call add=f.take("Runtime.addBinding");f.binding=add.params.getString("name");f.answer(add,object());
   Call hello=f.take("Runtime.evaluate");JSONObject command=hello.dispatch();
   f.epoch=command.getString("epoch");f.channel=command.optString("channel");
   f.answer(hello,object("result",object("type","boolean","value",true)));
   f.message("ready",null,null);f.acknowledgeEvaluations();f.message("registered","target-A",null);
   check(f.a.ready.contains(true)&&f.a.reasons.isEmpty(),"Listed worker needing startup stayed unavailable without a wake reply");
   check(f.a.replies.isEmpty()&&f.responses()==0,"Worker startup supplied authentication consent");
   check(Collections.frequency(f.queue.delays,10000L)==1,"Existing-worker startup extended the handshake deadline");
   f.queue.deadlines.remove(0).run();f.queue.pump();
   check(f.a.reasons.isEmpty()&&f.count("ServiceWorker.startWorker")==1,"Completed startup retried after its original deadline");
  }
 }
 // A handshake that times out is tried again while views remain; until then challenges are
 // not offered to the app, and a later worker handshake registers every view again.
 static void timeoutRetry()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray()));
   Runnable timeout=f.queue.deadlines.remove(0);f.queue.deadlines.clear();timeout.run();f.queue.pump();
   check(f.a.reasons.size()==1&&f.a.reasons.get(0).startsWith("extension worker not ready within 10 s (stage discovery")
       &&f.a.reasons.get(0).endsWith("; retrying"),"Timeout reported as "+f.a.reasons);
   check(f.queue.deadlines.size()==1,"Timed-out handshake was not scheduled again");
   for(Call c:f.calls)c.taken=true;
   f.queue.deadlines.remove(0).run();f.queue.pump();
   f.handshake();
   check(f.a.ready.get(f.a.ready.size()-1)==Boolean.TRUE,"Retried handshake did not register the view");
   check(f.a.replies.isEmpty()&&f.responses()==0,"Retry answered or offered a challenge");
  }
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   for(int i=0;i<6;i++){
    Runnable timeout=f.queue.deadlines.remove(0);f.queue.deadlines.clear();timeout.run();f.queue.pump();
    if(i<5){check(f.queue.deadlines.size()==1,"Retry "+i+" missing");f.queue.deadlines.remove(0).run();f.queue.pump();}
   }
   check(f.queue.deadlines.isEmpty()&&!f.a.reasons.get(f.a.reasons.size()-1).endsWith("; retrying"),"Retries are not bounded");
  }
 }
 // Diagnostics name the failed stage; they never carry protocol or authentication data.
 static void unavailableReasons()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0x800705B4,WebViewAuthBridge.EXTENSION);
   check(f.a.reasons.equals(List.of("extension setup not finished within 15 s")),"Setup timeout reported as "+f.a.reasons);
   f.b.endpoint.installed(0x80004005,WebViewAuthBridge.EXTENSION);
   check(f.b.reasons.equals(List.of("extension install failed (0x80004005)")),"Install failure reported as "+f.b.reasons);
  }
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,"another-extension");
   check(f.a.reasons.equals(List.of("installed extension has another identity")),"Wrong identity reported as "+f.a.reasons);
  }
  try(Fixture f=new Fixture()){
   f.start();f.message("unavailable",null,null);
   for(Port port:List.of(f.a,f.b))check(port.reasons.equals(List.of("worker could not list DevTools targets"))
       &&port.ready.get(port.ready.size()-1)==Boolean.FALSE,"Worker unavailability reported as "+port.reasons);
  }
 }

 // Each retry of a failed handshake waits twice as long as the one before: 1, 2, 4, 8, 16 s.
 static void backoffDelays()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   List<Long> retries=new ArrayList<>();
   for(int i=0;i<6;i++){
    check(f.queue.delays.get(f.queue.delays.size()-1)==10000L,"Handshake "+i+" has no 10 s deadline");
    Runnable timeout=f.queue.deadlines.remove(0);f.queue.deadlines.clear();int before=f.queue.delays.size();timeout.run();f.queue.pump();
    if(f.queue.delays.size()>before){retries.add(f.queue.delays.get(before));f.queue.deadlines.remove(0).run();f.queue.pump();}
   }
   check(retries.equals(List.of(1000L,2000L,4000L,8000L,16000L)),"Retry delays were "+retries);
  }
 }
 // A retry scheduled while views remained does nothing once the last view has closed.
 static void retriesStopWithLastView()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   Runnable timeout=f.queue.deadlines.remove(0);f.queue.deadlines.clear();timeout.run();f.queue.pump();
   check(f.queue.deadlines.size()==1&&f.a.reasons.get(0).endsWith("; retrying"),"No retry was scheduled");
   f.a.endpoint.close();f.queue.pump();
   long discovery=f.count("Target.setDiscoverTargets"),commands=f.calls.size();
   f.queue.deadlines.remove(0).run();f.queue.pump();
   check(f.count("Target.setDiscoverTargets")==discovery&&f.calls.size()==commands&&f.queue.deadlines.isEmpty(),
       "A retry ran after the last WebView closed");
   check(f.a.reasons.size()==1,"A closed view was told about a retry");
  }
  // A view installed after the last one closed starts a fresh broker with its own retry budget.
  try(Fixture f=new Fixture()){f.start();}
 }
 // An attach answered after its round was abandoned is detached, never kept or used.
 static void lateAttachDetached()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   Call attach=f.take("Target.attachToTarget");
   // The native side reports the bridge unavailable: generation bumped, round abandoned.
   f.a.endpoint.unavailable("native auth setup failed");f.queue.pump();
   f.answer(attach,object("sessionId","late-1"));
   List<Call> detached=f.detaches("late-1");
   check(detached.size()==1&&detached.get(0).token==0&&detached.get(0).session.isEmpty(),"Late attach after unavailable() leaked its session");
   check(!f.sessions.contains("late-1:worker")&&!f.a.nativeSessions.containsKey("late-1"),"Late attach session was registered");
   check(f.count("Runtime.enable")==0,"Late attach session was used");
  }
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   Call attach=f.take("Target.attachToTarget");
   // The handshake times out; its retry is under way when the old attach finally answers.
   Runnable timeout=f.queue.deadlines.remove(0);f.queue.deadlines.clear();timeout.run();f.queue.pump();
   f.queue.deadlines.remove(0).run();f.queue.pump();
   f.answer(attach,object("sessionId","late-2"));
   check(f.detaches("late-2").size()==1,"Late attach after a timeout leaked its session");
   // Chromium reports that detach with the worker's target id: it must not restart this round.
   long rounds=f.count("Target.setDiscoverTargets");
   f.event(f.a,"Target.detachedFromTarget",object("sessionId","late-2","targetId","worker"),"");
   check(f.count("Target.setDiscoverTargets")==rounds,"Detaching a late session restarted the retried handshake");
   f.handshake();
   f.event(f.a,"Target.detachedFromTarget",object("sessionId","late-2","targetId","worker"),"");
   check(f.count("Target.setDiscoverTargets")==rounds&&f.a.ready.get(f.a.ready.size()-1)==Boolean.TRUE,
       "Detaching a late session restarted a ready bridge");
   // The current session detaching still restarts the handshake.
   f.event(f.a,"Target.detachedFromTarget",object("sessionId",f.session,"targetId","worker"),"");
   check(f.count("Target.setDiscoverTargets")==rounds+1,"Detaching the current worker session did not restart");
   f.session="session-3";f.handshake();
   check(f.a.ready.get(f.a.ready.size()-1)==Boolean.TRUE&&f.detaches(f.session).isEmpty(),"The retried handshake was disturbed by the late attach");
   check(f.a.nativeSessions.keySet().equals(Set.of(f.session)),"Native sessions were "+f.a.nativeSessions);
  }
 }
 static void protocolErrorDiagnostics()throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.answer(f.take("Target.setDiscoverTargets"),object());
   f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
   f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
   f.answer(f.take("Runtime.enable"),object());
   f.queue.deadlines.remove(f.queue.deadlines.size()-1).run();f.queue.pump();
   f.answer(f.take("Runtime.disable"),object("error",object("code",-32001,"message","private protocol details")));
   f.answer(f.take("Runtime.enable"),object("error",object("code",-32000,"message","private protocol details")));
   check(f.count("Runtime.addBinding")==0&&f.a.replies.isEmpty(),"Protocol diagnostics changed authentication acceptance");
   f.queue.deadlines.remove(0).run();f.queue.pump();
   String reason=f.a.reasons.get(0);
   check(reason.contains("stage worker context")&&reason.contains("2 protocol errors (last method Runtime.enable, code -32000)"),
       "Protocol error count/method/code absent from timeout summary: "+reason);
   check(!reason.contains("private protocol details")&&!reason.contains("session-1")&&!reason.contains(WebViewAuthBridge.WORKER),
       "Protocol diagnostics disclosed a payload or opaque target identity");
  }
 }
 static void workerReadinessDiagnostics()throws Exception {
  for(String state:List.of("binding-unavailable","listener-onAuthRequired-registration-failed","private protocol password")) {
   try(Fixture f=new Fixture()){
    f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
    f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
    f.answer(f.take("Target.setDiscoverTargets"),object());
    f.answer(f.take("Target.getTargets"),object("targetInfos",new JSONArray().put(object("targetId","worker","type","service_worker","url",WebViewAuthBridge.WORKER))));
    f.answer(f.take("Target.attachToTarget"),object("sessionId",f.session));
     f.event(f.a,"Runtime.executionContextCreated",object("context",object("id",f.context,"origin",WebViewAuthBridge.WORKER)),f.session);
    f.answer(f.take("Runtime.enable"),object());
    f.answer(f.take("Runtime.addBinding"),object());
    f.answer(f.take("Runtime.evaluate"),object("result",object("type","object","value",object("ready",false,"reason",state))));
    check(f.a.ready.isEmpty(),"A diagnostic readiness object admitted a target");
    f.queue.deadlines.remove(0).run();f.queue.pump();
    String reason=f.a.reasons.get(0);
    check(reason.contains(state.equals("private protocol password")?"stage worker listener initialization":"stage worker "+state),
            "Worker readiness state missing from bounded timeout diagnostic: "+reason);
    check(!reason.contains("private protocol password"),"Worker readiness leaked arbitrary data");
   }
  }
 }
 public static void main(String[] args)throws Exception {
  try(Fixture f=new Fixture()){
   f.a.endpoint.installed(0,WebViewAuthBridge.EXTENSION);f.queue.pump();
   f.answer(f.take("Target.getTargetInfo"),object("targetInfo",object("targetId","target-A")));
   f.handshake(true);
  }
  unavailableReasons();identity();retirement();restart();delayedStopEvent();repeatedWorkerRestart();addingViewDuringRestart();wakeAndWorkerOrigin();waitingWorker();freshWorkerContext();enabledWorkerContext();unansweredWake();listedWorkerNeedsWake();timeoutRetry();backoffDelays();retriesStopWithLastView();lateAttachDetached();protocolErrorDiagnostics();workerReadinessDiagnostics();
  // A last view's owner can be destroyed and recreated without leaking the singleton.
  for(int i=0;i<3;i++)try(Fixture f=new Fixture()){f.start();}
  System.out.println("WebViewAuthBridgeTest passed: "+checks+" checks");
 }
}
