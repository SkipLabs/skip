import type {
  ptr,
  Links,
  Utils,
  ToWasmManager,
  Environment,
  Nullable,
  Shared,
  Pointer,
} from "../../skipwasm-std/index.js";
import type * as Internal from "@skipruntime/core/internal.js";
import type {
  Reducer,
  Mapper,
  LazyCompute,
  ExternalService,
  SharedCollections,
  Resource,
  HandlerInfo,
  ServiceDefinition,
  ChangeManager,
  AsyncFunction,
} from "@skipruntime/core";
import {
  ToBinding,
  type JSONLazyCompute,
  type JSONMapper,
  type ServiceInstance,
} from "@skipruntime/core";

import type {
  FromBinding,
  Handle,
  Notifier,
} from "@skipruntime/core/binding.js";

import type { Json } from "@skipruntime/core/json.js";
import {
  toPtr,
  toNullablePtr,
  toNullablePointer,
  SKJSONShared,
} from "../../skipwasm-json/skjson.js";

export interface FromWasm {
  // NonEmptyIterator
  SkipRuntime_NonEmptyIterator__next(
    values: ptr<Internal.NonEmptyIterator>,
  ): Nullable<ptr<Internal.CJSON>>;

  // Mapper
  SkipRuntime_createMapper<
    K1 extends Json,
    V1 extends Json,
    K2 extends Json,
    V2 extends Json,
  >(
    ref: Handle<HandlerInfo<Mapper<K1, V1, K2, V2>>>,
  ): ptr<Internal.Mapper>;

  // LazyCompute

  SkipRuntime_createLazyCompute<K extends Json, V extends Json>(
    ref: Handle<HandlerInfo<LazyCompute<K, V>>>,
  ): ptr<Internal.LazyCompute>;

  // ExternalService

  SkipRuntime_createExternalService(
    ref: Handle<ExternalService>,
  ): ptr<Internal.ExternalService>;

  // CollectionWriter

  SkipRuntime_CollectionWriter__update(
    name: ptr<Internal.String>,
    values: ptr<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
    isInit: boolean,
  ): ptr<Internal.CJSON>;

  // Resource

  SkipRuntime_createResource(
    ref: Handle<Resource<SharedCollections>>,
  ): ptr<Internal.Resource>;

  // Service

  SkipRuntime_createService(
    ref: Handle<ServiceDefinition>,
  ): ptr<Internal.Service>;

  // Collection

  SkipRuntime_Collection__getArray(
    collection: ptr<Internal.String>,
    key: ptr<Internal.CJSON>,
  ): ptr<Internal.CJArray<Internal.CJSON>>;

  SkipRuntime_Collection__map(
    collection: ptr<Internal.String>,
    mapper: ptr<Internal.Mapper>,
  ): ptr<Internal.String>;

  SkipRuntime_Collection__mapReduce(
    collection: ptr<Internal.String>,
    mapper: ptr<Internal.Mapper>,
    reducer: ptr<Internal.Reducer>,
  ): ptr<Internal.String>;
  SkipRuntime_Collection__nativeMapReduce(
    collection: ptr<Internal.String>,
    mapper: ptr<Internal.Mapper>,
    reducer: ptr<Internal.String>,
  ): ptr<Internal.String>;

  SkipRuntime_Collection__reduce(
    collection: ptr<Internal.String>,
    reducer: ptr<Internal.Reducer>,
  ): ptr<Internal.String>;
  SkipRuntime_Collection__nativeReduce(
    collection: ptr<Internal.String>,
    reducer: ptr<Internal.String>,
  ): ptr<Internal.String>;

  SkipRuntime_Collection__slice(
    collection: ptr<Internal.String>,
    range: ptr<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
  ): ptr<Internal.String>;

  SkipRuntime_Collection__take(
    collection: ptr<Internal.String>,
    limit: bigint,
  ): ptr<Internal.String>;

  SkipRuntime_Collection__merge(
    collection: ptr<Internal.String>,
    others: ptr<Internal.CJArray<Internal.CJString>>,
  ): ptr<Internal.String>;

  SkipRuntime_Collection__size(collection: ptr<Internal.String>): bigint;

  // LazyCollection

  SkipRuntime_LazyCollection__getArray(
    collection: ptr<Internal.String>,
    key: ptr<Internal.CJSON>,
  ): ptr<Internal.CJArray<Internal.CJSON>>;

  // Notifier

  SkipRuntime_createNotifier<K extends Json, V extends Json>(
    notifier: Handle<Notifier<K, V>>,
  ): ptr<Internal.Notifier>;

  // Runtime

  SkipRuntime_Runtime__createResource(
    identifier: ptr<Internal.String>,
    resource: ptr<Internal.String>,
    params: ptr<Internal.CJSON>,
  ): ptr<Internal.CJSON>;

  SkipRuntime_Runtime__getAll(
    resource: ptr<Internal.String>,
    params: ptr<Internal.CJSON>,
  ): ptr<Internal.CJArray | Internal.CJFloat>;

  SkipRuntime_Runtime__getForKey(
    resource: ptr<Internal.String>,
    params: ptr<Internal.CJSON>,
    key: ptr<Internal.CJSON>,
  ): ptr<Internal.CJArray | Internal.CJFloat>;

  SkipRuntime_Runtime__closeResource(
    identifier: ptr<Internal.String>,
  ): Handle<Error>;

  SkipRuntime_Runtime__subscribe(
    collection: ptr<Internal.String>,
    notifier: ptr<Internal.Notifier>,
    watermark: Nullable<ptr<Internal.String>>,
  ): bigint;

  SkipRuntime_Runtime__unsubscribe(id: ptr<Internal.String>): Handle<Error>;

  SkipRuntime_Runtime__update(
    input: ptr<Internal.String>,
    values: ptr<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
  ): ptr<Internal.CJSON>;

  SkipRuntime_Runtime__updateAll(
    collections: ptr<Internal.CJObject>,
  ): ptr<Internal.CJSON>;

  SkipRuntime_Runtime__fork(name: ptr<Internal.String>): Handle<Error>;
  SkipRuntime_Runtime__merge(
    ignore: ptr<Internal.CJArray<Internal.CJString>>,
    allowSync: boolean,
  ): ptr<Internal.CJSON>;
  SkipRuntime_Runtime__abortFork(): Handle<Error>;
  SkipRuntime_Runtime__forkExists(name: ptr<Internal.String>): number;
  SkipRuntime_Runtime__reload(
    service: ptr<Internal.Service>,
  ): ptr<Internal.CJArray<Internal.CJFloat>>;
  SkipRuntime_Runtime__closeResourceStreams(
    streams: ptr<Internal.CJArray<Internal.CJString>>,
  ): Handle<Error>;

  SkipRuntime_getSkipPersistentSize(): bigint;
  // Reducer

  SkipRuntime_createReducer<K1 extends Json, V1 extends Json>(
    ref: Handle<HandlerInfo<Reducer<K1, V1>>>,
  ): ptr<Internal.Reducer>;

  // initService
  SkipRuntime_initService(service: ptr<Internal.Service>): ptr<Internal.CJSON>;

  // closeClose
  SkipRuntime_closeService(): Handle<Error> | Handle<Promise<void>>;

  // Context

  SkipRuntime_Context__createLazyCollection(
    compute: ptr<Internal.LazyCompute>,
  ): ptr<Internal.String>;

  SkipRuntime_Context__jsonExtract(
    from: ptr<Internal.CJObject>,
    pattern: ptr<Internal.String>,
  ): ptr<Internal.CJArray>;

  SkipRuntime_Context__useExternalResource(
    service: ptr<Internal.String>,
    identifier: ptr<Internal.String>,
    params: ptr<Internal.CJSON>,
  ): ptr<Internal.String>;

  SkipRuntime_Context__asyncCall(
    fn: Handle<HandlerInfo<AsyncFunction<Json, Json>>>,
    input: ptr<Internal.CJSON>,
  ): ptr<Internal.CJObject>;
}

interface ToWasm {
  //
  SkipRuntime_getErrorHdl(exn: ptr<Internal.Exception>): Handle<Error>;
  SkipRuntime_pushContext(refs: ptr<Internal.Context>): void;
  SkipRuntime_popContext(): void;
  SkipRuntime_getContext(): Nullable<ptr<Internal.Context>>;
  SkipRuntime_getFork(): Nullable<ptr<Internal.String>>;
  SkipRuntime_getChangeManager(): number;
  SkipRuntime_callGCConfigProvider(): ptr<Internal.CJSON>;

  // Mapper

  SkipRuntime_Mapper__mapEntry(
    mapper: Handle<HandlerInfo<JSONMapper>>,
    key: ptr<Internal.CJSON>,
    values: ptr<Internal.NonEmptyIterator>,
  ): ptr<Internal.CJArray>;

  SkipRuntime_Mapper__getInfo(
    mapper: Handle<HandlerInfo<JSONMapper>>,
  ): ptr<Internal.CJObject>;

  SkipRuntime_Mapper__isEquals(
    mapper: Handle<HandlerInfo<JSONMapper>>,
    other: Handle<HandlerInfo<JSONMapper>>,
  ): number;

  SkipRuntime_deleteMapper(mapper: Handle<HandlerInfo<JSONMapper>>): void;

  // LazyCompute

  SkipRuntime_LazyCompute__compute(
    lazyCompute: Handle<HandlerInfo<JSONLazyCompute>>,
    self: ptr<Internal.String>,
    key: ptr<Internal.CJSON>,
  ): ptr<Internal.CJArray>;

  SkipRuntime_LazyCompute__getInfo(
    mapper: Handle<HandlerInfo<JSONLazyCompute>>,
  ): ptr<Internal.CJObject>;

  SkipRuntime_LazyCompute__isEquals(
    mapper: Handle<HandlerInfo<JSONLazyCompute>>,
    other: Handle<HandlerInfo<JSONLazyCompute>>,
  ): number;

  SkipRuntime_deleteLazyCompute(
    mapper: Handle<HandlerInfo<JSONLazyCompute>>,
  ): void;

  // Resource

  SkipRuntime_Resource__instantiate(
    resource: Handle<Resource<SharedCollections>>,
    collections: ptr<Internal.CJObject>,
  ): ptr<Internal.String>;

  SkipRuntime_deleteResource(
    resource: Handle<Resource<SharedCollections>>,
  ): void;

  // ServiceDefinition

  SkipRuntime_ServiceDefinition__createGraph(
    resource: Handle<ServiceDefinition>,
    collections: ptr<Internal.CJObject>,
  ): ptr<Internal.CJObject>;

  SkipRuntime_ServiceDefinition__inputs(
    skservice: Handle<ServiceDefinition>,
  ): ptr<Internal.CJArray<Internal.CJSON>>;

  SkipRuntime_ServiceDefinition__resources(
    skservice: Handle<ServiceDefinition>,
  ): ptr<Internal.CJArray<Internal.CJSON>>;

  SkipRuntime_ServiceDefinition__initialData(
    skservice: Handle<ServiceDefinition>,
    name: ptr<Internal.String>,
  ): ptr<Internal.CJArray<Internal.CJSON>>;

  SkipRuntime_ServiceDefinition__buildResource(
    skservice: Handle<ServiceDefinition>,
    name: ptr<Internal.String>,
    skparams: ptr<Internal.CJObject>,
  ): ptr<Internal.Resource>;

  SkipRuntime_ServiceDefinition__subscribe(
    skservice: Handle<ServiceDefinition>,
    external: ptr<Internal.String>,
    writerId: ptr<Internal.String>,
    instance: ptr<Internal.String>,
    resource: ptr<Internal.String>,
    skparams: ptr<Internal.CJObject>,
  ): Handle<Promise<void>>;

  SkipRuntime_ServiceDefinition__unsubscribe(
    skservice: Handle<ServiceDefinition>,
    external: ptr<Internal.String>,
    instance: ptr<Internal.String>,
  ): void;

  SkipRuntime_ServiceDefinition__shutdown(
    skservice: Handle<ServiceDefinition>,
    external: ptr<Internal.String>,
  ): Handle<Promise<unknown>>;

  SkipRuntime_deleteService(service: Handle<ServiceDefinition>): void;

  // ChangeManager

  SkipRuntime_ChangeManager__needInputReload(
    skservice: Handle<ChangeManager>,
    name: ptr<Internal.String>,
  ): number;

  SkipRuntime_ChangeManager__needResourceReload(
    skservice: Handle<ChangeManager>,
    name: ptr<Internal.String>,
  ): number;

  SkipRuntime_ChangeManager__needExternalServiceReload(
    skmanager: Handle<ChangeManager>,
    name: ptr<Internal.String>,
    resource: ptr<Internal.String>,
  ): number;

  // Notifier

  SkipRuntime_Notifier__subscribed<K extends Json, V extends Json>(
    notifier: Handle<Notifier<K, V>>,
  ): void;

  SkipRuntime_Notifier__notify<K extends Json, V extends Json>(
    notifier: Handle<Notifier<K, V>>,
    values: ptr<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
    watermark: ptr<Internal.String>,
    isUpdates: number,
  ): void;

  SkipRuntime_Notifier__close<K extends Json, V extends Json>(
    notifier: Handle<Notifier<K, V>>,
  ): void;

  SkipRuntime_deleteNotifier<K extends Json, V extends Json>(
    notifier: Handle<Notifier<K, V>>,
  ): void;

  // Reducer

  SkipRuntime_Reducer__init(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): ptr<Internal.CJSON>;

  SkipRuntime_Reducer__add(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    acc: ptr<Internal.CJSON>,
    value: ptr<Internal.CJSON>,
  ): ptr<Internal.CJSON>;

  SkipRuntime_Reducer__remove(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    acc: ptr<Internal.CJSON>,
    value: ptr<Internal.CJSON>,
  ): Nullable<ptr<Internal.CJSON>>;

  SkipRuntime_Reducer__isEquals(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    other: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): number;

  SkipRuntime_Reducer__getInfo(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): ptr<Internal.CJObject>;

  SkipRuntime_deleteReducer(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): void;

  // AsyncFunction

  SkipRuntime_AsyncFunction__getInfo(
    fn: Handle<HandlerInfo<AsyncFunction<Json, Json>>>,
  ): ptr<Internal.CJObject>;

  SkipRuntime_deleteAsyncFunction(
    fn: Handle<HandlerInfo<AsyncFunction<Json, Json>>>,
  ): void;

  // AsyncCache

  SkipRuntime_AsyncCache__get(
    callId: ptr<Internal.String>,
  ): Nullable<ptr<Internal.CJSON>>;
}

export class WasmFromBinding implements FromBinding {
  constructor(
    private utils: Utils,
    private fromWasm: FromWasm,
  ) {}

  SkipRuntime_NonEmptyIterator__next(
    values: Pointer<Internal.NonEmptyIterator>,
  ): Nullable<Pointer<Internal.CJSON>> {
    return toNullablePointer(
      this.fromWasm.SkipRuntime_NonEmptyIterator__next(toPtr(values)),
    );
  }

  SkipRuntime_createMapper<
    K1 extends Json,
    V1 extends Json,
    K2 extends Json,
    V2 extends Json,
  >(
    ref: Handle<HandlerInfo<Mapper<K1, V1, K2, V2>>>,
  ): Pointer<Internal.Mapper> {
    return this.fromWasm.SkipRuntime_createMapper(ref);
  }

  SkipRuntime_createLazyCompute<K extends Json, V extends Json>(
    ref: Handle<HandlerInfo<LazyCompute<K, V>>>,
  ): Pointer<Internal.LazyCompute> {
    return this.fromWasm.SkipRuntime_createLazyCompute(ref);
  }

  SkipRuntime_createExternalService(
    ref: Handle<ExternalService>,
  ): Pointer<Internal.ExternalService> {
    return this.fromWasm.SkipRuntime_createExternalService(ref);
  }

  SkipRuntime_CollectionWriter__update(
    name: string,
    values: Pointer<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
    isInit: boolean,
  ): ptr<Internal.CJSON> {
    return this.fromWasm.SkipRuntime_CollectionWriter__update(
      this.utils.exportString(name),
      toPtr(values),
      isInit,
    );
  }

  SkipRuntime_createResource(
    ref: Handle<Resource<SharedCollections>>,
  ): Pointer<Internal.Resource> {
    return this.fromWasm.SkipRuntime_createResource(ref);
  }

  SkipRuntime_createService(
    ref: Handle<ServiceDefinition>,
  ): Pointer<Internal.Service> {
    return this.fromWasm.SkipRuntime_createService(ref);
  }

  SkipRuntime_Collection__getArray(
    collection: string,
    key: Pointer<Internal.CJSON>,
  ): Pointer<Internal.CJArray<Internal.CJSON>> {
    return this.fromWasm.SkipRuntime_Collection__getArray(
      this.utils.exportString(collection),
      toPtr(key),
    );
  }

  SkipRuntime_Collection__map(
    collection: string,
    mapper: Pointer<Internal.Mapper>,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__map(
        this.utils.exportString(collection),
        toPtr(mapper),
      ),
    );
  }

  SkipRuntime_Collection__mapReduce(
    collection: string,
    mapper: Pointer<Internal.Mapper>,
    reducer: Pointer<Internal.Reducer>,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__mapReduce(
        this.utils.exportString(collection),
        toPtr(mapper),
        toPtr(reducer),
      ),
    );
  }

  SkipRuntime_Collection__nativeMapReduce(
    collection: string,
    mapper: Pointer<Internal.Mapper>,
    reducer: string,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__nativeMapReduce(
        this.utils.exportString(collection),
        toPtr(mapper),
        this.utils.exportString(reducer),
      ),
    );
  }

  SkipRuntime_Collection__reduce(
    collection: string,
    reducer: Pointer<Internal.Reducer>,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__reduce(
        this.utils.exportString(collection),
        toPtr(reducer),
      ),
    );
  }

  SkipRuntime_Collection__nativeReduce(
    collection: string,
    reducer: string,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__nativeReduce(
        this.utils.exportString(collection),
        this.utils.exportString(reducer),
      ),
    );
  }

  SkipRuntime_Collection__slice(
    collection: string,
    range: Pointer<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__slice(
        this.utils.exportString(collection),
        toPtr(range),
      ),
    );
  }

  SkipRuntime_Collection__take(collection: string, limit: bigint): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__take(
        this.utils.exportString(collection),
        limit,
      ),
    );
  }

  SkipRuntime_Collection__merge(
    collection: string,
    others: Pointer<Internal.CJArray<Internal.CJString>>,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Collection__merge(
        this.utils.exportString(collection),
        toPtr(others),
      ),
    );
  }

  SkipRuntime_Collection__size(collection: string): bigint {
    return this.fromWasm.SkipRuntime_Collection__size(
      this.utils.exportString(collection),
    );
  }

  SkipRuntime_LazyCollection__getArray(
    collection: string,
    key: Pointer<Internal.CJSON>,
  ): Pointer<Internal.CJArray<Internal.CJSON>> {
    return this.fromWasm.SkipRuntime_LazyCollection__getArray(
      this.utils.exportString(collection),
      toPtr(key),
    );
  }

  SkipRuntime_createNotifier<K extends Json, V extends Json>(
    ref: Handle<Notifier<K, V>>,
  ): Pointer<Internal.Notifier> {
    return this.fromWasm.SkipRuntime_createNotifier(ref);
  }

  SkipRuntime_Runtime__createResource(
    identifier: string,
    resource: string,
    params: Pointer<Internal.CJSON>,
  ): ptr<Internal.CJSON> {
    return this.fromWasm.SkipRuntime_Runtime__createResource(
      this.utils.exportString(identifier),
      this.utils.exportString(resource),
      toPtr(params),
    );
  }

  SkipRuntime_Runtime__getAll(
    resource: string,
    params: Pointer<Internal.CJSON>,
  ): Pointer<Internal.CJArray | Internal.CJFloat> {
    return this.fromWasm.SkipRuntime_Runtime__getAll(
      this.utils.exportString(resource),
      toPtr(params),
    );
  }

  SkipRuntime_Runtime__getForKey(
    resource: string,
    params: Pointer<Internal.CJSON>,
    key: Pointer<Internal.CJSON>,
  ): Pointer<Internal.CJArray | Internal.CJFloat> {
    return this.fromWasm.SkipRuntime_Runtime__getForKey(
      this.utils.exportString(resource),
      toPtr(params),
      toPtr(key),
    );
  }

  SkipRuntime_Runtime__closeResource(identifier: string): Handle<Error> {
    return this.fromWasm.SkipRuntime_Runtime__closeResource(
      this.utils.exportString(identifier),
    );
  }

  SkipRuntime_Runtime__subscribe(
    collection: string,
    notifier: Pointer<Internal.Notifier>,
    watermark: Nullable<string>,
  ): bigint {
    return this.fromWasm.SkipRuntime_Runtime__subscribe(
      this.utils.exportString(collection),
      toPtr(notifier),
      watermark ? this.utils.exportString(watermark) : null,
    );
  }

  SkipRuntime_Runtime__unsubscribe(id: string): Handle<Error> {
    return this.fromWasm.SkipRuntime_Runtime__unsubscribe(
      this.utils.exportString(id),
    );
  }

  SkipRuntime_Runtime__update(
    input: string,
    values: Pointer<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
  ): ptr<Internal.CJSON> {
    return this.fromWasm.SkipRuntime_Runtime__update(
      this.utils.exportString(input),
      toPtr(values),
    );
  }

  SkipRuntime_Runtime__updateAll(
    collections: Pointer<Internal.CJObject>,
  ): ptr<Internal.CJSON> {
    return this.fromWasm.SkipRuntime_Runtime__updateAll(toPtr(collections));
  }

  SkipRuntime_Runtime__fork(name: string): Handle<Error> {
    return this.fromWasm.SkipRuntime_Runtime__fork(
      this.utils.exportString(name),
    );
  }

  SkipRuntime_Runtime__forkExists(name: string): boolean {
    return (
      this.fromWasm.SkipRuntime_Runtime__forkExists(
        this.utils.exportString(name),
      ) != 0
    );
  }

  SkipRuntime_Runtime__merge(
    ignore: ptr<Internal.CJArray<Internal.CJString>>,
    allowSync: boolean,
  ): Pointer<Internal.CJSON> {
    return this.fromWasm.SkipRuntime_Runtime__merge(toPtr(ignore), allowSync);
  }

  SkipRuntime_Runtime__abortFork(): Handle<Error> {
    return this.fromWasm.SkipRuntime_Runtime__abortFork();
  }

  SkipRuntime_Runtime__reload(
    service: Pointer<Internal.Service>,
  ): Pointer<Internal.CJArray<Internal.CJFloat>> {
    return this.fromWasm.SkipRuntime_Runtime__reload(toPtr(service));
  }

  SkipRuntime_Runtime__closeResourceStreams(
    streams: ptr<Internal.CJArray<Internal.CJString>>,
  ): Handle<Error> {
    return this.fromWasm.SkipRuntime_Runtime__closeResourceStreams(
      toPtr(streams),
    );
  }

  SkipRuntime_getSkipPersistentSize(): bigint {
    return this.fromWasm.SkipRuntime_getSkipPersistentSize();
  }

  SkipRuntime_createReducer<K1 extends Json, V1 extends Json>(
    ref: Handle<HandlerInfo<Reducer<K1, V1>>>,
  ): Pointer<Internal.Reducer> {
    return this.fromWasm.SkipRuntime_createReducer(ref);
  }

  SkipRuntime_initService(
    service: Pointer<Internal.Service>,
  ): Pointer<Internal.CJSON> {
    return this.fromWasm.SkipRuntime_initService(toPtr(service));
  }

  SkipRuntime_closeService(): Handle<Error> | Handle<Promise<void>> {
    return this.fromWasm.SkipRuntime_closeService();
  }

  SkipRuntime_Context__createLazyCollection(
    compute: Pointer<Internal.LazyCompute>,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Context__createLazyCollection(toPtr(compute)),
    );
  }

  SkipRuntime_Context__jsonExtract(
    from: Pointer<Internal.CJObject>,
    pattern: string,
  ): Pointer<Internal.CJArray> {
    return this.fromWasm.SkipRuntime_Context__jsonExtract(
      toPtr(from),
      this.utils.exportString(pattern),
    );
  }

  SkipRuntime_Context__useExternalResource(
    service: string,
    identifier: string,
    params: Pointer<Internal.CJSON>,
  ): string {
    return this.utils.importString(
      this.fromWasm.SkipRuntime_Context__useExternalResource(
        this.utils.exportString(service),
        this.utils.exportString(identifier),
        toPtr(params),
      ),
    );
  }

  SkipRuntime_Context__asyncCall(
    fn: Handle<HandlerInfo<AsyncFunction<Json, Json>>>,
    input: Pointer<Internal.CJSON>,
  ): Pointer<Internal.CJObject> {
    return this.fromWasm.SkipRuntime_Context__asyncCall(fn, toPtr(input));
  }
}

class LinksImpl implements Links {
  private tobinding!: ToBinding;
  private utils!: Utils;

  constructor(private readonly env: Environment) {}

  complete(utils: Utils, exports: object) {
    this.utils = utils;
    const fromBinding = new WasmFromBinding(utils, exports as FromWasm);
    this.tobinding = new ToBinding(
      fromBinding,
      utils.runWithGc.bind(utils),
      () => (this.env.shared.get("SKJSON")! as SKJSONShared).converter,
      (skExc: Pointer<Internal.Exception>) =>
        this.utils.getErrorObject(toPtr(skExc)),
    );

    this.env.shared.set(
      "ServiceInstanceFactory",
      new ServiceInstanceFactory(
        this.tobinding.initService.bind(this.tobinding),
      ),
    );
  }

  throwExternalException(err: unknown): never {
    return this.utils.throwExternalException(err);
  }

  //
  getErrorHdl(exn: ptr<Internal.Exception>): Handle<Error> {
    return this.tobinding.SkipRuntime_getErrorHdl(exn);
  }

  pushContext(context: ptr<Internal.Context>) {
    this.tobinding.SkipRuntime_pushContext(context);
  }

  popContext() {
    this.tobinding.SkipRuntime_popContext();
  }

  getContext() {
    return toNullablePtr(this.tobinding.SkipRuntime_getContext());
  }

  getFork() {
    const fork = this.tobinding.SkipRuntime_getFork();
    return fork ? this.utils.exportString(fork) : null;
  }

  getChangeManager() {
    return this.tobinding.SkipRuntime_getChangeManager();
  }

  callGCConfigProvider(): ptr<Internal.CJSON> {
    return toPtr(this.tobinding.SkipRuntime_callGCConfigProvider());
  }

  // Mapper

  mapEntryOfMapper(
    skmapper: Handle<HandlerInfo<JSONMapper>>,
    key: ptr<Internal.CJSON>,
    values: ptr<Internal.NonEmptyIterator>,
  ): ptr<Internal.CJArray> {
    return toPtr(
      this.tobinding.SkipRuntime_Mapper__mapEntry(skmapper, key, values),
    );
  }

  getInfoOfMapper(
    skmapper: Handle<HandlerInfo<JSONMapper>>,
  ): ptr<Internal.CJObject> {
    return toPtr(this.tobinding.SkipRuntime_Mapper__getInfo(skmapper));
  }

  isEqualsOfMapper(
    mapper: Handle<HandlerInfo<JSONMapper>>,
    other: Handle<HandlerInfo<JSONMapper>>,
  ): number {
    return this.tobinding.SkipRuntime_Mapper__isEquals(mapper, other);
  }

  deleteMapper(mapper: Handle<HandlerInfo<JSONMapper>>) {
    this.tobinding.SkipRuntime_deleteMapper(mapper);
  }

  // AsyncFunction

  getInfoOfAsyncFunction(
    fn: Handle<HandlerInfo<AsyncFunction<Json, Json>>>,
  ): ptr<Internal.CJObject> {
    return toPtr(this.tobinding.SkipRuntime_AsyncFunction__getInfo(fn));
  }

  deleteAsyncFunction(fn: Handle<HandlerInfo<AsyncFunction<Json, Json>>>) {
    this.tobinding.SkipRuntime_deleteAsyncFunction(fn);
  }

  // AsyncCache

  getOfAsyncCache(callId: ptr<Internal.String>): Nullable<ptr<Internal.CJSON>> {
    if (callId === 0) return null;
    const result = this.tobinding.SkipRuntime_AsyncCache__get(
      this.utils.importString(callId),
    );
    return result === null ? null : toPtr(result);
  }

  // LazyCompute

  computeOfLazyCompute(
    sklazyCompute: Handle<HandlerInfo<JSONLazyCompute>>,
    skself: ptr<Internal.String>,
    skkey: ptr<Internal.CJSON>,
  ) {
    return toPtr(
      this.tobinding.SkipRuntime_LazyCompute__compute(
        sklazyCompute,
        this.utils.importString(skself),
        skkey,
      ),
    );
  }

  getInfoOfLazyCompute(
    lc: Handle<HandlerInfo<JSONLazyCompute>>,
  ): ptr<Internal.CJObject> {
    return toPtr(this.tobinding.SkipRuntime_LazyCompute__getInfo(lc));
  }

  isEqualsOfLazyCompute(
    lc: Handle<HandlerInfo<JSONLazyCompute>>,
    other: Handle<HandlerInfo<JSONLazyCompute>>,
  ): number {
    return this.tobinding.SkipRuntime_LazyCompute__isEquals(lc, other);
  }

  deleteLazyCompute(lazyCompute: Handle<HandlerInfo<JSONLazyCompute>>) {
    this.tobinding.SkipRuntime_deleteLazyCompute(lazyCompute);
  }

  // Resource

  instantiateOfResource(
    skresource: Handle<Resource<SharedCollections>>,
    skcollections: ptr<Internal.CJObject>,
  ): ptr<Internal.String> {
    return this.utils.exportString(
      this.tobinding.SkipRuntime_Resource__instantiate(
        skresource,
        skcollections,
      ),
    );
  }

  deleteResource(resource: Handle<Resource<SharedCollections>>) {
    this.tobinding.SkipRuntime_deleteResource(resource);
  }

  // ServiceDefinition

  createGraphOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
    skcollections: ptr<Internal.CJObject>,
  ) {
    return toPtr(
      this.tobinding.SkipRuntime_ServiceDefinition__createGraph(
        skservice,
        skcollections,
      ),
    );
  }

  inputsOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
  ): ptr<Internal.CJArray<Internal.CJSON>> {
    return toPtr(
      this.tobinding.SkipRuntime_ServiceDefinition__inputs(skservice),
    );
  }

  resourcesOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
  ): ptr<Internal.CJArray<Internal.CJSON>> {
    return toPtr(
      this.tobinding.SkipRuntime_ServiceDefinition__resources(skservice),
    );
  }

  initialDataOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
    name: ptr<Internal.String>,
  ): ptr<Internal.CJArray<Internal.CJSON>> {
    return toPtr(
      this.tobinding.SkipRuntime_ServiceDefinition__initialData(
        skservice,
        this.utils.importString(name),
      ),
    );
  }

  buildResourceOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
    name: ptr<Internal.String>,
    skparams: ptr<Internal.CJObject>,
  ): ptr<Internal.Resource> {
    return toPtr(
      this.tobinding.SkipRuntime_ServiceDefinition__buildResource(
        skservice,
        this.utils.importString(name),
        skparams,
      ),
    );
  }

  subscribeOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
    external: ptr<Internal.String>,
    writerId: ptr<Internal.String>,
    instance: ptr<Internal.String>,
    resource: ptr<Internal.String>,
    skparams: ptr<Internal.CJObject>,
  ): Handle<Promise<void>> {
    return this.tobinding.SkipRuntime_ServiceDefinition__subscribe(
      skservice,
      this.utils.importString(external),
      this.utils.importString(writerId),
      this.utils.importString(instance),
      this.utils.importString(resource),
      skparams,
    );
  }

  unsubscribeOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
    external: ptr<Internal.String>,
    instance: ptr<Internal.String>,
  ): void {
    this.tobinding.SkipRuntime_ServiceDefinition__unsubscribe(
      skservice,
      this.utils.importString(external),
      this.utils.importString(instance),
    );
  }

  shutdownOfServiceDefinition(
    skservice: Handle<ServiceDefinition>,
  ): Handle<Promise<unknown>> {
    return this.tobinding.SkipRuntime_ServiceDefinition__shutdown(skservice);
  }

  deleteService(service: Handle<ServiceDefinition>) {
    this.tobinding.SkipRuntime_deleteService(service);
  }

  // ChangeManager

  needInputReloadOfChangeManager(
    skmanager: Handle<ChangeManager>,
    name: ptr<Internal.String>,
  ): number {
    return this.tobinding.SkipRuntime_ChangeManager__needInputReload(
      skmanager,
      this.utils.importString(name),
    );
  }

  needResourceReloadOfChangeManager(
    skmanager: Handle<ChangeManager>,
    name: ptr<Internal.String>,
  ): number {
    return this.tobinding.SkipRuntime_ChangeManager__needResourceReload(
      skmanager,
      this.utils.importString(name),
    );
  }

  needExternalServiceReloadOfChangeManager(
    skmanager: Handle<ChangeManager>,
    name: ptr<Internal.String>,
    resource: ptr<Internal.String>,
  ): number {
    return this.tobinding.SkipRuntime_ChangeManager__needExternalServiceReload(
      skmanager,
      this.utils.importString(name),
      this.utils.importString(resource),
    );
  }

  // Notifier
  notifyOfNotifier<K extends Json, V extends Json>(
    sknotifier: Handle<Notifier<K, V>>,
    skvalues: ptr<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
    watermark: ptr<Internal.String>,
    isUpdates: number,
  ) {
    this.tobinding.SkipRuntime_Notifier__notify(
      sknotifier,
      skvalues,
      this.utils.importString(watermark),
      isUpdates,
    );
  }

  subscribedOfNotifier<K extends Json, V extends Json>(
    sknotifier: Handle<Notifier<K, V>>,
  ) {
    this.tobinding.SkipRuntime_Notifier__subscribed(sknotifier);
  }

  closeOfNotifier<K extends Json, V extends Json>(
    sknotifier: Handle<Notifier<K, V>>,
  ) {
    this.tobinding.SkipRuntime_Notifier__close(sknotifier);
  }

  deleteNotifier<K extends Json, V extends Json>(
    notifier: Handle<Notifier<K, V>>,
  ) {
    this.tobinding.SkipRuntime_deleteNotifier(notifier);
  }

  // Reducer

  initOfReducer(skreducer: Handle<HandlerInfo<Reducer<Json, Json>>>) {
    return toPtr(this.tobinding.SkipRuntime_Reducer__init(skreducer));
  }

  addOfReducer(
    skreducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    skacc: ptr<Internal.CJSON>,
    skvalue: ptr<Internal.CJSON>,
  ) {
    return toPtr(
      this.tobinding.SkipRuntime_Reducer__add(skreducer, skacc, skvalue),
    );
  }

  removeOfReducer(
    skreducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    skacc: ptr<Internal.CJSON>,
    skvalue: ptr<Internal.CJSON>,
  ) {
    return toNullablePtr(
      this.tobinding.SkipRuntime_Reducer__remove(skreducer, skacc, skvalue),
    );
  }

  isEqualsOfReducer(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    other: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): number {
    return this.tobinding.SkipRuntime_Reducer__isEquals(reducer, other);
  }

  getInfoOfReducer(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): ptr<Internal.CJSON> {
    return toPtr(this.tobinding.SkipRuntime_Reducer__getInfo(reducer));
  }

  deleteReducer(reducer: Handle<HandlerInfo<Reducer<Json, Json>>>) {
    this.tobinding.SkipRuntime_deleteReducer(reducer);
  }
}

export class ServiceInstanceFactory implements Shared {
  constructor(
    private readonly init: (
      service: Internal.AnySkipService,
    ) => Promise<ServiceInstance>,
  ) {}

  initService(service: Internal.AnySkipService): Promise<ServiceInstance> {
    return this.init(service);
  }

  getName() {
    return "ServiceInstanceFactory";
  }
}

class Manager implements ToWasmManager {
  constructor(private readonly env: Environment) {}

  //
  prepare(wasm: object) {
    const links = new LinksImpl(this.env);
    const toWasm = wasm as ToWasm;
    const wrap = <Args extends unknown[], R>(
      fn: (...args: Args) => R,
    ): ((...args: Args) => R) => {
      return (...args: Args): R => {
        try {
          return fn(...args);
        } catch (exn) {
          return links.throwExternalException(exn);
        }
      };
    };

    //

    toWasm.SkipRuntime_getErrorHdl = wrap(links.getErrorHdl.bind(links));
    toWasm.SkipRuntime_pushContext = wrap(links.pushContext.bind(links));
    toWasm.SkipRuntime_popContext = wrap(links.popContext.bind(links));
    toWasm.SkipRuntime_getContext = wrap(links.getContext.bind(links));
    toWasm.SkipRuntime_getFork = wrap(links.getFork.bind(links));
    toWasm.SkipRuntime_getChangeManager = wrap(
      links.getChangeManager.bind(links),
    );
    toWasm.SkipRuntime_callGCConfigProvider = wrap(
      links.callGCConfigProvider.bind(links),
    );

    // Mapper

    toWasm.SkipRuntime_Mapper__mapEntry = wrap(
      links.mapEntryOfMapper.bind(links),
    );
    toWasm.SkipRuntime_Mapper__getInfo = wrap(
      links.getInfoOfMapper.bind(links),
    );
    toWasm.SkipRuntime_Mapper__isEquals = wrap(
      links.isEqualsOfMapper.bind(links),
    );
    toWasm.SkipRuntime_deleteMapper = wrap(links.deleteMapper.bind(links));

    // AsyncFunction

    toWasm.SkipRuntime_AsyncFunction__getInfo = wrap(
      links.getInfoOfAsyncFunction.bind(links),
    );
    toWasm.SkipRuntime_deleteAsyncFunction = wrap(
      links.deleteAsyncFunction.bind(links),
    );

    // AsyncCache

    toWasm.SkipRuntime_AsyncCache__get = wrap(
      links.getOfAsyncCache.bind(links),
    );

    // LazyCompute

    toWasm.SkipRuntime_LazyCompute__compute = wrap(
      links.computeOfLazyCompute.bind(links),
    );
    toWasm.SkipRuntime_LazyCompute__getInfo = wrap(
      links.getInfoOfLazyCompute.bind(links),
    );
    toWasm.SkipRuntime_LazyCompute__isEquals = wrap(
      links.isEqualsOfLazyCompute.bind(links),
    );
    toWasm.SkipRuntime_deleteLazyCompute = wrap(
      links.deleteLazyCompute.bind(links),
    );

    // Resource

    toWasm.SkipRuntime_Resource__instantiate = wrap(
      links.instantiateOfResource.bind(links),
    );
    toWasm.SkipRuntime_deleteResource = wrap(links.deleteResource.bind(links));

    // ServiceDefinition

    toWasm.SkipRuntime_ServiceDefinition__createGraph = wrap(
      links.createGraphOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_ServiceDefinition__inputs = wrap(
      links.inputsOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_ServiceDefinition__resources = wrap(
      links.resourcesOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_ServiceDefinition__initialData = wrap(
      links.initialDataOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_ServiceDefinition__buildResource = wrap(
      links.buildResourceOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_ServiceDefinition__subscribe = wrap(
      links.subscribeOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_ServiceDefinition__unsubscribe = wrap(
      links.unsubscribeOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_ServiceDefinition__shutdown = wrap(
      links.shutdownOfServiceDefinition.bind(links),
    );
    toWasm.SkipRuntime_deleteService = wrap(links.deleteService.bind(links));

    // ChangeManager

    toWasm.SkipRuntime_ChangeManager__needInputReload = wrap(
      links.needInputReloadOfChangeManager.bind(links),
    );
    toWasm.SkipRuntime_ChangeManager__needResourceReload = wrap(
      links.needResourceReloadOfChangeManager.bind(links),
    );
    toWasm.SkipRuntime_ChangeManager__needExternalServiceReload = wrap(
      links.needExternalServiceReloadOfChangeManager.bind(links),
    );

    // Notifier

    toWasm.SkipRuntime_Notifier__subscribed = wrap(
      links.subscribedOfNotifier.bind(links),
    );
    toWasm.SkipRuntime_Notifier__notify = wrap(
      links.notifyOfNotifier.bind(links),
    );
    toWasm.SkipRuntime_Notifier__close = wrap(
      links.closeOfNotifier.bind(links),
    );
    toWasm.SkipRuntime_deleteNotifier = wrap(links.deleteNotifier.bind(links));

    // Reducer

    toWasm.SkipRuntime_Reducer__init = wrap(links.initOfReducer.bind(links));
    toWasm.SkipRuntime_Reducer__add = wrap(links.addOfReducer.bind(links));
    toWasm.SkipRuntime_Reducer__remove = wrap(
      links.removeOfReducer.bind(links),
    );
    toWasm.SkipRuntime_Reducer__isEquals = wrap(
      links.isEqualsOfReducer.bind(links),
    );
    toWasm.SkipRuntime_Reducer__getInfo = wrap(
      links.getInfoOfReducer.bind(links),
    );
    toWasm.SkipRuntime_deleteReducer = wrap(links.deleteReducer.bind(links));

    return links;
  }
}

/* @sk init */
export function init(env: Environment) {
  return Promise.resolve(new Manager(env));
}
